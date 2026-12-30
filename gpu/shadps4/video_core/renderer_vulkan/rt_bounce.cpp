// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_bounce.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <optional>
#include <span>
#include <string>

#include <fmt/format.h>
#include <vk_mem_alloc.h>

#include "common/assert.h"
#include "video_core/host_shaders/rt_bounce_albedo_debug_comp.h"
#include "video_core/host_shaders/rt_bounce_blur_comp.h"
#include "video_core/host_shaders/rt_bounce_cache_comp.h"
#include "video_core/host_shaders/rt_bounce_cache_update_comp.h"
#include "video_core/host_shaders/rt_bounce_capture_comp.h"
#include "video_core/host_shaders/rt_bounce_eye_comp.h"
#include "video_core/host_shaders/rt_bounce_material_comp.h"
#include "video_core/host_shaders/rt_bounce_path_close_comp.h"
#include "video_core/host_shaders/rt_bounce_path_cost_comp.h"
#include "video_core/host_shaders/rt_bounce_path_comp.h"
#include "video_core/host_shaders/rt_bounce_path_nobounce_comp.h"
#include "video_core/host_shaders/rt_bounce_path_nodirect_comp.h"
#ifndef BB_PT_PUBLIC
#include "video_core/host_shaders/rt_bounce_path_probe_comp.h"
#endif
#include "video_core/host_shaders/rt_bounce_path_span_comp.h"
#include "video_core/host_shaders/rt_bounce_path_timing_comp.h"
#include "video_core/host_shaders/rt_bounce_path_filter_comp.h"
#include "video_core/host_shaders/rt_bounce_path_final_comp.h"
#include "video_core/host_shaders/rt_bounce_path_temporal_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_lobe_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_final_lobe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_fast_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_sharp_trace_comp.h"
#include "video_core/host_shaders/rt_bounce_sharp_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_later_trace_comp.h"
#include "video_core/host_shaders/rt_bounce_later_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_later_close_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_lobe_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_final_lobe_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lamp_mask_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lamp_mask_full_comp.h"
#include "video_core/host_shaders/rt_bounce_path_raygen_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_path_raygen_full_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_sharp_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_sharp_full_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_later_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_later_full_raygen_comp.h"
#include "video_core/host_shaders/rt_path_stats_comp.h"
#ifndef BB_PT_PUBLIC
#ifdef BB_SHARC
#include "video_core/host_shaders/rt_bounce_path_sharc_comp.h"
#include "video_core/host_shaders/rt_bounce_path_sharc_probe_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_path_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_sharc_update_comp.h"
#include "video_core/host_shaders/rt_sharc_resolve_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_air_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_close_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_early_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_early_probe_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_final_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_mirror_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_path_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_reflect_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_resolve_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_update_comp.h"
#include "video_core/host_shaders/rt_sharc_shared_water_comp.h"
#endif
#include "video_core/host_shaders/rt_bounce_reflect_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_ser_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_path_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_path_ser_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_probe_expanded_comp.h"
#include "video_core/host_shaders/rt_bounce_path_raygen_full_comp.h"
#include "video_core/host_shaders/rt_bounce_later_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_leaf_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_leaf_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_direct_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_direct_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_direct_leaf_fast_comp.h"
#include "video_core/host_shaders/rt_bounce_direct_leaf_raygen_comp.h"
#include "video_core/host_shaders/rt_bounce_lean_fog_volume_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_direct_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_final_direct_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_rough_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_share_comp.h"
#include "video_core/host_shaders/rt_bounce_path_lobe_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_r2_comp.h"
#include "video_core/host_shaders/rt_bounce_path_r2_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_rr_adaptive_comp.h"
#include "video_core/host_shaders/rt_bounce_path_rr_adaptive_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_restir_comp.h"
#include "video_core/host_shaders/rt_bounce_path_restir_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_solid_moon_comp.h"
#include "video_core/host_shaders/rt_bounce_path_cutout_comp.h"
#include "video_core/host_shaders/rt_bounce_path_cutout_moon_comp.h"
#include "video_core/host_shaders/rt_cutout_mask_comp.h"
#include "video_core/renderer_vulkan/rt_alpha_textures.h"
#include "video_core/renderer_vulkan/rt_cutout_plan.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/host_shaders/rt_bounce_sampling_history_comp.h"
#endif
#include "video_core/host_shaders/rt_bounce_particle_volume_comp.h"
#include "video_core/host_shaders/rt_bounce_pre_effects_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_comp.h"
#include "video_core/host_shaders/rt_bounce_learn_comp.h"
#include "video_core/host_shaders/rt_bounce_flags.h"
#include "video_core/host_shaders/rt_bounce_reflect_final_comp.h"
#include "video_core/host_shaders/rt_bounce_mirror_comp.h"
#include "video_core/host_shaders/rt_bounce_water_surface_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_flow_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_shade_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_air_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_beams_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_volume_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_apply_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_integrate_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_tiles_comp.h"
#include "video_core/host_shaders/rt_bounce_fog_shape_comp.h"
#include "video_core/host_shaders/rt_bounce_sky_comp.h"
#include "video_core/host_shaders/rt_bounce_temporal_comp.h"
#include "video_core/host_shaders/rt_exposure_comp.h"
#include "video_core/host_shaders/rt_fog_scale_comp.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/rt_breadcrumbs.h"
#include "video_core/renderer_vulkan/rt_baked.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_circular_particles.h"
#ifndef BB_PT_PUBLIC
#include "video_core/renderer_vulkan/rt_lamp_grid.h"
#endif
#include "video_core/renderer_vulkan/rt_profile.h"
#ifdef BB_NRD
#include "video_core/renderer_vulkan/rt_nrd_diffuse.h"
#endif
#include "video_core/renderer_vulkan/rt_tuning.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_object_motion.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

#include "bbport_lamp_markers.h"
#include "video_core/renderer_vulkan/rt_movable_objects.h"
#include "bbport_pt_log.h"
#include "bbport_settings.h"

namespace Vulkan {

namespace {
constexpr u32 GlassEntries = 16384; ///< geometry cache entries; matches rt_bounce.comp GlassEntries
}

namespace {

/// Bytes of FrameData before the lights.
constexpr u32 FrameBeamPlanes = 496 + 64 * RtBounce::MaxWindowLights;
constexpr u32 FrameHeader = FrameBeamPlanes + 16 * RtBounce::MaxWindowLights;
static_assert(sizeof(RtBounce::FrameData) == FrameHeader + 96 * RtBounce::MaxLights);
static_assert(offsetof(RtBounce::FrameData, beam_planes) == FrameBeamPlanes);
static_assert(offsetof(RtBounce::FrameData, lights) == FrameHeader);
/// Bytes of FrameData before the lamp shapes (`lamp_shape` in rt_bounce.comp), which follow the
/// 3 x MaxLights vec4 of `lights`.
constexpr u32 FrameShapes = FrameHeader + 48 * RtBounce::MaxLights;
static_assert(offsetof(RtBounce::FrameData, lamp_shapes) == FrameShapes);

#ifndef BB_PT_PUBLIC
// The optional grid starts after the entire glass mask, even when no glass is visible.
constexpr auto LampGridOffset = sizeof(RtBounce::FrameData) + sizeof(Rt::GlassCoverage::Tiles);
static_assert(LampGridOffset % 16 == 0 && offsetof(Rt::LampGrid::Grid, masks) == 16);
static_assert(sizeof(Rt::LampGrid::Grid) == 16 + 3 * 128 * 32);

// Three nine-bit percentages fit in the spare sky-shape word. The marker keeps the
// bit pattern a normal float and distinguishes zero light from the neutral sentinel.
constexpr u32 BounceSourceBits(float sky, float sun, float lamps) {
    const auto percent = [](float x) { return u32(x * 100.0f + 0.5f); };
    if (sky == 1.0f && sun == 1.0f && lamps == 1.0f) return 0;
    return 0x20000000u | percent(sky) | (percent(sun) << 9) | (percent(lamps) << 18);
}
static_assert(BounceSourceBits(1, 1, 1) == 0 && BounceSourceBits(0, 0, 0) == 0x20000000u);
static_assert(BounceSourceBits(0.01f, 2.5f, 4) == (0x20000001u | (250u << 9) | (400u << 18)));
#endif

/// An area light's shape in the lamp table (FrameData::lamp_shapes; docs/RT_SHADOWS.md, "Area
/// lights"): the unit normal of the lit face with 1/reach^2, then the half-width and half-height
/// axes in world metres. The width axis is level and perpendicular to the facing; for a light
/// facing straight up or down it starts along world x. Both axes are then rotated about the
/// facing by the light's turn. `half_diagonal` receives the half diagonal (m), by which the
/// light's cull sphere exceeds its reach.
std::array<float, 12> PanelShape(const RtMeshMarks::PointLightAt& l, float reach,
                                 float& half_diagonal) {
    std::array<float, 3> n = l.facing;
    float n2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
    if (!(n2 > 1e-8f) || !std::isfinite(n2)) {
        n = {0.0f, 0.0f, 1.0f};
        n2 = 1.0f;
    }
    for (float& v : n) {
        v /= std::sqrt(n2);
    }
    // Width axis: up x n (level); for a nearly vertical n, world x made perpendicular to n.
    std::array<float, 3> t = std::abs(n[1]) < 0.99f
                                 ? std::array<float, 3>{n[2], 0.0f, -n[0]}
                                 : std::array<float, 3>{1.0f - n[0] * n[0], -n[0] * n[1],
                                                        -n[0] * n[2]};
    const float t_length = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
    for (float& v : t) {
        v /= std::max(t_length, 1e-6f);
    }
    // Height axis: n x t, which points up the face of a level-facing light.
    std::array<float, 3> b{n[1] * t[2] - n[2] * t[1], n[2] * t[0] - n[0] * t[2],
                           n[0] * t[1] - n[1] * t[0]};
    // Rotate both axes about n. A positive turn moves the width axis toward the height axis.
    if (l.turn != 0.0f && std::isfinite(l.turn)) {
        const float a = l.turn * (3.14159265f / 180.0f), c = std::cos(a), sn = std::sin(a);
        const std::array<float, 3> t0 = t, b0 = b;
        for (size_t k = 0; k < 3; ++k) {
            t[k] = c * t0[k] + sn * b0[k];
            b[k] = c * b0[k] - sn * t0[k];
        }
    }
    const float hw = 0.5f * std::max(l.width, 0.0f), hh = 0.5f * std::max(l.height, 0.0f);
    half_diagonal = std::sqrt(hw * hw + hh * hh);
    return {n[0],      n[1],      n[2],      1.0f / (reach * reach),
            t[0] * hw, t[1] * hw, t[2] * hw, 0.0f,
            b[0] * hh, b[1] * hh, b[2] * hh, 0.0f};
}

// Aim in the vertical plane of the rectangle normal. For a vertical normal, aim toward
// world +Z when tilting away from the pole so the choice of heading is stable.
std::array<float, 3> PlacedBeamDirection(const std::array<float, 12>& shape, float tilt) {
    const std::array<float, 3> normal{shape[0], shape[1], shape[2]};
    if (tilt == 0.0f || !std::isfinite(tilt)) {
        return normal;
    }
    constexpr float Radians = 3.14159265f / 180.0f;
    constexpr float Pole = 90.0f * Radians;
    const float horizontal = std::hypot(normal[0], normal[2]);
    const float elevation = std::atan2(normal[1], horizontal) - tilt * Radians;
    if (elevation <= -Pole) {
        return {0.0f, -1.0f, 0.0f};
    }
    if (elevation >= Pole) {
        return {0.0f, 1.0f, 0.0f};
    }
    const float level = std::cos(elevation);
    const float y = std::sin(elevation);
    if (horizontal == 0.0f) {
        return {0.0f, y, level};
    }
    return {level * (normal[0] / horizontal), y, level * (normal[2] / horizontal)};
}

// Constants passed to rt_bounce.comp.
constexpr float RayLength = 8.0f;       ///< m; the lamps reach 1-6 m
constexpr float SkyRayLength = 60.0f;   ///< m; with the sky, a ray that gets this far escapes
constexpr float SunRayLength = 500.0f;  ///< m; shadow rays toward the sun at hits
constexpr float OffScreenAlbedo = 0.3f; ///< albedo of hits the G-buffer does not show
constexpr float FireflyClamp = 4.0f;    ///< brightest sample (luminance)
constexpr float HistoryFrames = 12.0f;  ///< maximum frames accumulated
/// Reference luminance for Automatic exposure before tone mapping.
constexpr float EyeKey = 0.03f;
/// The settings' adaptation times mean within 5% of the target, which is three time constants.
constexpr float EyeTimeConstants = 3.0f;
/// Frames the exposure stays applied without a measured picture (a loading screen has none).
constexpr u32 EyeUnmeasuredFrames = 8;

// Fade measurement is independent of camera exposure and stops once the cache can fill.
constexpr u32 CacheFadeRecords = 120;

struct EyePush {
    float use_effects; ///< Learn lamp glow from the effects.
    u32 fade_groups;   ///< CAPTURE's workgroups, or zero outside the startup fade.
    u32 fade_row;      ///< CAPTURE's workgroups per row.
};

/// Push constants of rt_exposure.comp (RtBounce::ApplyExposure).
struct ExposurePush {
    s32 mode;     ///< 0: picture to a level, 1: to a smaller level, 2: to a larger, 3: onto it
    float glare;  ///< share of the picture the levels replace
    float levels; ///< levels summed in the largest
    float expose; ///< 1 = multiply by the eye adaptation's exposure
    std::array<s32, 4> control; ///< meter, reset, grade preview flags, local
    std::array<float, 4> limits; ///< key, least gain, largest gain, bias in stops
    std::array<float, 4> response; ///< brightening and dimming shares, recovery, knee
    std::array<float, 4> scene_info; ///< render width, height and camera jitter in render pixels
    std::array<float, 4> local_options; ///< strength, gain map, and output pixel for the probe
    std::array<float, 4> grade{}, tint{};
};
static_assert(offsetof(ExposurePush, grade) == 96 && offsetof(ExposurePush, tint) == 112 &&
              sizeof(ExposurePush) == 128);
constexpr u32 ExposureHistogramBytes = 256 * sizeof(u32);
constexpr u32 ExposureLocalTile = 32;
constexpr u32 ExposureLocalBins = 32;
constexpr u32 EyeStateBytes = 4 * sizeof(float);
/// Maximum glare levels. The largest is a quarter of the picture, each next one half the last.
constexpr u32 GlareLevels = 6;

/// Push constants of rt_fog_scale.comp (RtBounce::ScaleGameFog).
struct FogScalePush {
    float scale;  ///< "The game's own fog": multiplies the fog amounts
    u32 classes;  ///< material classes in the table
};
static_assert(sizeof(FogScalePush) == 8);

/// Push constants of every pass except EYE (rt_bounce.comp `Push`); each pass reads its own.
struct PassPush {
    /// CACHE: x=1 publishes the live count after the scan.
    /// CACHE_UPDATE: x is indirect rays per entry, y is the lamp candidate target.
    /// REFLECT_LOBE: x=1 traces pixels.
    /// RR_ROULETTE: x=1 enables probabilistic termination on later bounces.
    /// Expanded probes and continuation shaders use y=1 to prioritize sharp reflections.
    std::array<s32, 2> step;
    s32 spacing = 0;    ///< BLUR: tap spacing. CAPTURE: startup fade. REFLECT_FINAL: filter enabled.
    s32 no_history = 0; ///< TEMPORAL and REFLECT_FINAL: bit 0 discards history, bit 2 enables motion.
    float metal = 1.0f; ///< REFLECT_FINAL: metal reflectivity. RESTIR_GI: skylight gain.
    float glass_reflect = 1.0f; ///< REFLECT(_FINAL): scales see-through glass's reflection
    float glass_clear = 1.0f;   ///< REFLECT(_FINAL): the light behind the glass let through
    float mirror_f0 = 0.7f;     ///< REFLECT(_FINAL): mirrors' reflectance
    float glass_refraction = 0.0f; ///< REFLECT(_FINAL): flat glass thickness in metres.
    s32 reflect_bounces = 1;       ///< REFLECT(_FINAL): surfaces a reflection ray may follow
    float glass_grime = 0.3f;      ///< REFLECT_FINAL: scales the pane's own texture (scuffs)
    float water_plane_y = 0.0f;    ///< MIRROR: the height of the reflecting water
    s32 mirror_opaque = 0;         ///< MIRROR flags: 1 = the game's view was not drawn (alpha 1),
                                   ///< 2 = BB_RT_MIRROR_DEBUG, magenta where the pass writes.
                                   ///< WATER_SURFACE: the diagnostic view (rt_water_debug)
    s32 particle_grid = 0;         ///< Fill smoke and mist's light grid.
    /// REFLECT: rays per cell by gloss tier (BbSettings::ReflectRaysByTier).
    s32 reflect_rays_glossy = 4, reflect_rays_mid = 2, reflect_rays_rough = 1;
    s32 path_view = 0;             ///< FINAL PATH: the debug view (Options::path_view)
    s32 sky_samples = 0;           ///< CAPTURE: 1 = take the sky map's samples
    /// TRACE, REFLECT, REFLECT_FINAL: Sharp highlights (Options::sharp_metal), metals only.
    float sharp_metal = 0.0f;
    /// REFLECT(_FINAL): the game gloss at which upward-facing ground gets the per-pixel wet-ground
    /// mirror ray in full (RtTuning::WetGloss). The ray blends in over the 0.1 below that.
    float wet_gloss = 0.85f;
    /// WATER_SURFACE: the surface's reflectivity relative to water's own
    /// (RtTuning::WaterReflectivity).
    float water_reflectivity = 1.0f;
    /// Bits 0-2 select the water guides, game layer and shore copy. Bits 3 and 4 select
    /// full color and the original tint fade from the same optional attachment.
    s32 water_guides = 0;
    /// WATER_SURFACE: the light on the game's layer under the water
    /// (RtTuning::WaterLayerLight; 0 = unlit, as the game draws it).
    float water_layer_light = 1.0f;
};

// Volumetric fog (docs/RT_SHADOWS.md, "Volumetric fog"; passes FOG_TILES, FOG_VOLUME,
// FOG_INTEGRATE and FOG_APPLY of rt_bounce.comp).
constexpr float FogNear = 0.25f; ///< m; depth of the first slice
/// A froxel's history can be shorter near the camera (RtTuning::FogSettleNear): fully within
/// the first distance (m), easing back to RtTuning::FogSettle by the second.
constexpr float FogSettleNearWithin = 4.0f, FogSettleNearUntil = 16.0f;
/// The fog's own shadow (FOG_SHADE in rt_bounce.comp): the density grid's cells (x, y, z), a
/// cell's size (m) and how many cells lie below the camera's on each axis. The grid covers
/// 32 m to each side, 6 m below and 10 m above.
constexpr std::array<u32, 3> FogShadeCells{128, 32, 128};
constexpr float FogShadeCellSize = 0.5f;
constexpr std::array<s32, 3> FogShadeCellsBelow{64, 12, 64};
constexpr u64 FogShadeBytes = u64(FogShadeCells[0]) * FogShadeCells[1] * FogShadeCells[2] * 4;
/// The air's light (rt_bounce.comp FOG_AIR): the grid's cells (x, y, z), a cell's size (m) and
/// the cells below the camera's on each axis (48 m to each side, 12 m below, 20 m above). A
/// cell's light is the mean of its last FogAirRays rays. It takes a ray every FogAirEveryShown
/// frames while in view and every FogAirEveryElse frames otherwise; FogAirStageScan lists the
/// cells due and FogAirStageRays traces them.
constexpr std::array<u32, 3> FogAirCells{96, 32, 96};
constexpr float FogAirCellSize = 1.0f;
constexpr std::array<s32, 3> FogAirCellsBelow{48, 12, 48};
constexpr u64 FogAirCellCount = u64(FogAirCells[0]) * FogAirCells[1] * FogAirCells[2];
constexpr u32 FogAirRays = 160, FogAirEveryShown = 1, FogAirEveryElse = 4, FogAirEveryStable = 16;
static_assert(FogAirEveryStable % FogAirEveryElse == 0); // stable cells skip scheduled turns
constexpr s32 FogAirStageScan = 0, FogAirStageRays = 1;
/// The grid starts afresh after this long without a run (s), such as a load or another map.
constexpr float FogAirForgetAfter = 0.5f;
/// The window lights' beam maps (FOG_BEAMS): columns a side of a window's map, and the
/// buffer's size (two floats a column, a map per window light slot).
constexpr u32 FogBeamMapSize = 128;
constexpr u64 FogBeamMapBytes =
    u64(RtBounce::MaxWindowLights) * FogBeamMapSize * FogBeamMapSize * 2 * sizeof(float);
/// The fog's flow (FOG_FLOW in rt_bounce.comp): the largest grid (x, y, z), a cell's size
/// (m) and the cells below the camera's on each axis (16 m to each side, 5.5 m below, 2.5 m
/// above). The flow eases out over the outer 2 m; the room below keeps the ground mist out of
/// that margin when the camera looks down from above the hunter. The pressure solve's Jacobi
/// iteration count is even so the result ends in the half the last stage reads.
constexpr std::array<u32, 3> FogFlowCells{128, 32, 128};
constexpr float FogFlowCellSize = 0.25f;
constexpr s32 FogFlowCellsBelow = 22;
constexpr u64 FogFlowCellCount = u64(FogFlowCells[0]) * FogFlowCells[1] * FogFlowCells[2];
// Keep the allocation fixed and dispatch just the selected width. Four cells per metre keep
// even the odd metre widths centred and preserve the grid's height and resolution.
constexpr std::array<u32, 3> FogFlowGrid(u32 metres) {
    const u32 side = std::clamp<u32>(metres, BbSettings::FogPhysicsMin, BbSettings::FogPhysicsMax) * 4u;
    return {side, FogFlowCells[1], side};
}
static_assert(FogFlowCellSize * 4.0f == 1.0f && FogFlowGrid(32) == FogFlowCells);
static_assert(FogFlowGrid(4)[0] == 64 && FogFlowGrid(16)[0] == 64 && FogFlowGrid(17)[0] == 68);
static_assert(FogFlowGrid(20)[0] == 80 && FogFlowGrid(33) == FogFlowCells);
constexpr s32 FogFlowIterations = 12;
static_assert(FogFlowIterations % 2 == 0);
/// The flow's stages (PassPush::step[0]; FlowStage* in rt_bounce.comp).
constexpr s32 FogFlowStageBodies = 0, FogFlowStageSpread = 1, FogFlowStageAdvect = 2,
              FogFlowStageDivergence = 3, FogFlowStagePressure = 4, FogFlowStageProject = 5;
/// Limits of the flow's time step (s). Shorter and longer frames are stepped as these.
constexpr float FogFlowShortestStep = 1.0f / 240.0f, FogFlowLongestStep = 1.0f / 20.0f;
/// The flow starts from still air when its last run is longer ago than this (s).
constexpr float FogFlowForgetAfter = 0.25f;
/// The world's surfaces are tested again in a cell every this many runs (rt_bounce.comp
/// FlowSolidEvery).
constexpr u32 FogFlowSolidEvery = 8;
/// The fog's carry (rt_bounce.comp fog_flow_phase) drifts back by a factor of e in FogFlowReturn
/// seconds; with walls stopping the wind, only where no solid shelters the air.
constexpr float FogFlowReturn = 6.0f;
/// Gusts (rt_bounce.comp FlowGust). The wide eddies' mean speed is FogGustStill m/s plus
/// FogGustOfWind of the wind's speed, times the setting. The fine eddies add FogGustStirred
/// m/s in air a moving body stirred.
constexpr float FogGustStill = 0.04f, FogGustOfWind = 0.25f, FogGustStirred = 0.6f;
/// Gunshots and dust bursts punch the fog (RtBounce::FogPunch; FlowPunch and FogPunchFresh in
/// rt_bounce.comp). At most FogPunchesMost balls and channels are sent per frame; a burst
/// punches again as it grows, so one slam is several. A punch is sent for FogPunchShown
/// seconds after its flash (the flow acts on it over its first FlowPunchFor, and the froxels'
/// history is kept short over its first half second). A flash is kept FogPunchKeep seconds to
/// pair it with its hit. It punches in full at strength FogPunchFull (its colour's strongest
/// channel; a pistol's muzzle flash is 12.8). At setting 1 a channel's radius is
/// FogPunchChannelRadius (m) and a hit pushes the air at FogPunchHitSpeed (m/s).
constexpr u32 FogPunchesMost = 16;
constexpr float FogPunchShown = 0.6f, FogPunchKeep = 1.5f, FogPunchFull = 12.0f,
                FogPunchChannelRadius = 0.5f, FogPunchHitSpeed = 4.0f;
/// One impact gives one shove: a burst that starts within FogPunchJoinFor seconds of a punch's
/// first draw and touches its ball joins it. The ball grows to hold it, eased with time
/// constant FogPunchEase (s). A punch's shove and push build up over its first FogPunchShoveFor
/// seconds; the flow is sent the change since the last frame (rt_bounce.comp FlowPunch).
constexpr float FogPunchJoinFor = 0.3f, FogPunchEase = 0.08f, FogPunchShoveFor = 0.12f;
/// The camera's height above the storey it stands on (m). The ground mist keeps to that
/// storey (rt_bounce.comp MistMain), and the Everywhere fog's ground lies 0.2 m under it.
constexpr float FogStoreyUnder = 1.5f;
/// The game's camera orbits a point about this far ahead of it (m), at its own height when it
/// looks level; looking down, it rises above the hunter (3.5 m at the steepest). The fog's
/// grids keep to that point's height, so swinging the camera does not move them. Looking up,
/// the camera meets the ground and comes closer, and the grids keep to the eye.
constexpr float FogCameraOrbit = 3.7f;
/// The most froxels a grid can have; relit smoke's froxel marks hold that many.
constexpr u64 FogFroxelsMost = Shader::ParticleLight::FroxelCapacity;

/// The froxel grid for a picture: tiles across, tiles down, slices, and a tile's size (pixels).
struct FogGrid {
    std::array<u32, 3> size;
    u32 tile;
};

/// Tiles grow 4 pixels at a time until the grid fits in FogFroxelsMost, which the finest
/// grids need at large pictures.
constexpr FogGrid FogGridFor(u32 width, u32 height, u32 quality) {
    // Quality sets the initial tile size in pixels and the number of depth slices.
    constexpr std::array<u32, BbSettings::FogQualityCount> FogTiles{32, 24, 16, 16, 8};
    constexpr std::array<u32, BbSettings::FogQualityCount> FogSliceCounts{32, 48, 64, 128, 128};
    quality = std::min(quality, u32(FogTiles.size() - 1));
    const u32 slices = FogSliceCounts[quality];
    const u32 TileStep = 4, TileMost = 64;
    u32 tile = FogTiles[quality];
    const auto tiles = [&tile](u32 pixels) { return (pixels + tile - 1) / tile; };
    while (u64(tiles(width)) * tiles(height) * slices > FogFroxelsMost && tile < TileMost) {
        tile += TileStep;
    }
    return {{tiles(width), tiles(height), slices}, tile};
}

// The highest setting grows its tiles at these resolutions to fit the particle lighting buffer.
static_assert(FogGridFor(1920, 1080, 0).size == std::array<u32, 3>{60, 34, 32});
static_assert(FogGridFor(1920, 1080, 1).size == std::array<u32, 3>{80, 45, 48});
static_assert(FogGridFor(1920, 1080, 2).size == std::array<u32, 3>{120, 68, 64});
static_assert(FogGridFor(1920, 1080, 3).size == std::array<u32, 3>{120, 68, 128});
static_assert(FogGridFor(1920, 1080, 4).size == std::array<u32, 3>{160, 90, 128});
static_assert(FogGridFor(3840, 2160, 4).size == std::array<u32, 3>{160, 90, 128});

u32 FogNearLayerPairs(u32 layers, float distance) {
    if (layers < 2 || !std::isfinite(distance)) {
        return 0;
    }
    constexpr double PairReach = 4.0, PairThickness = 0.35;
    const double far_depth = std::max(distance, FogNear * 4.0f);
    const double log_pair_ratio = 2.0 * std::log(far_depth / FogNear) / layers;
    // A pair ending at depth z is z * (1 - exp(-log_pair_ratio)) thick. Limit the end
    // depth by both the thickness and the reach, then round down to a whole pair.
    const double last_depth = std::min(PairReach, PairThickness / -std::expm1(-log_pair_ratio));
    const double pairs = std::log(last_depth / FogNear) / log_pair_ratio;
    return u32(std::clamp(pairs, 0.0, double(layers / 2)));
}

/// FogParams in rt_bounce.comp (binding 50).
struct FogParams {
    std::array<float, 4> a, b, c;
    std::array<u32, 4> grid;
    std::array<float, 4> d, e, f, g, h;
    std::array<float, 4> far_shape, far_light, far_colour;
    std::array<u32, 4> far_lamps;
    std::array<float, 4> drift, noise, strands, settling;
    std::array<float, 4> shade; // self-shadow, cell size, held light, moving fog settle frames
    std::array<s32, 4> shade_first;
    std::array<u32, 4> shade_cells;
    std::array<float, 4> flow;
    std::array<s32, 4> flow_first, flow_shift;
    std::array<u32, 4> flow_cells;
    std::array<float, 4> flow_wind, flow_sweep, ground, flow_phase;
    std::array<s32, 4> mist_first;
    std::array<float, 4> levels, levels_first;
    std::array<s32, 4> air_first, air_before;
    std::array<u32, 4> air_cells;
    std::array<float, 4> air_step;
    std::array<float, 4> beams;
    std::array<float, 2> punches;
    std::array<u32, 2> counter_address; // the counter storage follows the mist map
    std::array<std::array<float, 4>, 4 * FogPunchesMost> punch;
};
/// The mist hints' map follows FogParams in the buffer (fog_level_map in rt_bounce.comp, which
/// declares MistLevelMapTiles vec4s). One updateBuffer writes it, so at most 65536 bytes.
constexpr u32 MistLevelMapTiles = RtMistLevels::Side * RtMistLevels::Side;
/// The ground mist (ground_mist and MistMain in rt_bounce.comp): one-metre columns round the
/// camera, MistCells a side, four floats a column, in two halves. FogShapeStepMist is
/// FOG_SHAPE's step for it (GroundMistStep).
constexpr s32 FogMistCells = 256;
constexpr u64 FogMistBytes = u64(FogMistCells) * FogMistCells * 2 * 4 * 4;
constexpr s32 FogShapeStepMist = 7;
constexpr u64 MistLevelMapBytes = u64(MistLevelMapTiles) * sizeof(RtMistLevels::MapTile);
constexpr u64 FogCounterOffset = sizeof(FogParams) + MistLevelMapBytes;
static_assert(MistLevelMapTiles == 2304, "rt_bounce.comp: fog_level_map's size");
static_assert(sizeof(FogParams) % 16 == 0 && MistLevelMapBytes <= 65536);
static_assert(offsetof(FogParams, counter_address) == 36 * 16 + 8);
/// Frames between two `RT fog:` log lines.
constexpr u32 FogLogFrames = 600;
/// The lamp flag of rt_bounce.comp for a long distance light; the far haze glows round it.
constexpr u32 LampFlagDistant = 8;
/// A game lamp without its range (RtTuning::LampNatural): the farthest its light is followed
/// (m), and a family B lamp's highlight scale times its radius squared. With that scale the
/// flat highlight and the inverse square law agree at half the radius.
constexpr float NaturalReachMost = 64.0f;
constexpr float NaturalHighlightB = 0.1875f;

/// Whether the fog keeps to the mist sprites' shape (FOG_SHAPE): on, with a splatting source.
bool FogShapeActive(const RtBounce::Options::Fog& fog) {
    return fog.on && fog.shape && fog.source != 0;
}

/// Whether relit smoke leaves fog of its own (FOG_SHAPE's second channel): an amount is set.
bool FogRelitActive(const RtBounce::Options::Fog& fog) {
    return fog.on && fog.smoke_amount > 0.0f;
}

// RT reflections (REFLECT and REFLECT_FINAL in rt_bounce.comp).
constexpr float ReflectMinGloss = 0.15f; ///< surfaces below this gloss are not traced
constexpr float ReflectClamp = 8.0f;     ///< brightest sample (luminance): lamp flames
/// Path tracing's spatial filter: a-trous passes, the tap spacing doubling from 1 pixel.
constexpr u32 PathFilterPasses = 4;
/// The sky map's directions. Its buffer holds two vec4s per direction (seen, looked up).
constexpr u32 SkyWidth = 32, SkyHeight = 16; ///< rt_bounce.comp SkyWidth, SkyHeight
constexpr u32 SkyBins = SkyWidth * SkyHeight;
/// Words in the Material buffer of rt_bounce.comp (the measures and probes; host memory).
constexpr u32 MaterialWords = 221;
constexpr u32 ReflectCountStorageWords = 16;
constexpr u32 ReflectSampleBase = 96; ///< First word of the sampled ray totals in Material.
constexpr u32 ReflectSampleWords = 8;
static_assert(ReflectSampleBase + ReflectSampleWords <= MaterialWords);
/// PathProbe in rt_bounce.comp: words, most lights recorded, first word of the window lights.
constexpr u32 PathProbeWords = 420, PathProbeLights = 5, PathProbeWindows = 256;
constexpr u32 PathProbeFirstContact = PathProbeWindows + 5 * RtBounce::MaxWindowLights + 1;
static_assert(PathProbeFirstContact + 3 == PathProbeWords);
#ifndef BB_PT_PUBLIC
constexpr u32 PathProbePreciseFirst = 52, PathProbePreciseEnd = 58;
static_assert(12 + 8 * PathProbeLights <= PathProbePreciseFirst && PathProbePreciseEnd <= 59);
#endif

constexpr vk::DescriptorSetLayoutBinding Binding(u32 binding, vk::DescriptorType type) {
    return {.binding = binding,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute};
}

/// Inverse of a 3x4 affine transform (rows).
std::array<float, 12> Inverse(const std::array<float, 12>& m) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9],
                i = m[10];
    const float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    const float s = det != 0.0f ? 1.0f / det : 0.0f;
    std::array<float, 12> r{};
    r[0] = A * s;
    r[1] = -(b * i - c * h) * s;
    r[2] = (b * f - c * e) * s;
    r[4] = B * s;
    r[5] = (a * i - c * g) * s;
    r[6] = -(a * f - c * d) * s;
    r[8] = C * s;
    r[9] = -(a * h - b * g) * s;
    r[10] = (a * e - b * d) * s;
    for (int row = 0; row < 3; ++row) {
        r[row * 4 + 3] =
            -(r[row * 4] * m[3] + r[row * 4 + 1] * m[7] + r[row * 4 + 2] * m[11]);
    }
    return r;
}

/// Logs the driver's statistics of a pipeline built with eCaptureStatisticsKHR
/// (VK_KHR_pipeline_executable_properties; docs/RT_SHADOWS.md, "Performance"). The registers
/// an invocation holds set how many subgroups share a multiprocessor to hide the rays' latency.
void ReportPipelineStats(vk::Device device, vk::Pipeline pipeline, const char* name) {
    const auto executables = device.getPipelineExecutablePropertiesKHR({.pipeline = pipeline});
    if (executables.result != vk::Result::eSuccess) {
        std::printf("RT pipeline %s: no statistics (%s)\n", name,
                    vk::to_string(executables.result).c_str());
        return;
    }
    for (u32 i = 0; i < executables.value.size(); ++i) {
        const auto stats = device.getPipelineExecutableStatisticsKHR(
            {.pipeline = pipeline, .executableIndex = i});
        if (stats.result != vk::Result::eSuccess) {
            continue;
        }
        std::string line;
        for (const auto& s : stats.value) {
            line += fmt::format("{}{} ", line.empty() ? "" : "; ", s.name.data());
            switch (s.format) {
            case vk::PipelineExecutableStatisticFormatKHR::eBool32:
                line += s.value.b32 ? "yes" : "no";
                break;
            case vk::PipelineExecutableStatisticFormatKHR::eInt64:
                line += std::to_string(s.value.i64);
                break;
            case vk::PipelineExecutableStatisticFormatKHR::eUint64:
                line += std::to_string(s.value.u64);
                break;
            case vk::PipelineExecutableStatisticFormatKHR::eFloat64:
                line += fmt::format("{:.2f}", s.value.f64);
                break;
            }
        }
        std::printf("RT pipeline %s (%s): %s\n", name, executables.value[i].name.data(),
                    line.c_str());
    }
}

/// The distance between two world points (m).
float Apart(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

} // namespace

#ifndef BB_PT_PUBLIC
#ifdef BB_SHARC
bool RtBounce::PrepareSharc(vk::CommandBuffer cmd, const FrameData& frame, bool clear, bool shared,
                            bool probing) {
    auto& failed = shared ? sharc.shared_failed : sharc.failed;
    auto& passes = shared ? sharc.all : sharc.diffuse;
    if (failed) {
        return false;
    }
    auto& query = passes.query[probing];
    if (!query.pipeline) {
        // These features are enabled when supported in Instance::CreateDevice. Keep the normal
        // trace if a required feature is missing, before asking the driver for a pipeline.
        const auto features = instance.GetPhysicalDevice()
                                  .getFeatures2<vk::PhysicalDeviceFeatures2,
                                                vk::PhysicalDeviceVulkan11Features,
                                                vk::PhysicalDeviceVulkan12Features>();
        const auto& vulkan12 = features.get<vk::PhysicalDeviceVulkan12Features>();
        if (!features.get<vk::PhysicalDeviceFeatures2>().features.shaderInt64 ||
            !features.get<vk::PhysicalDeviceVulkan11Features>().storageBuffer16BitAccess ||
            !vulkan12.shaderFloat16 || !vulkan12.shaderBufferInt64Atomics ||
            !vulkan12.bufferDeviceAddress) {
            failed = true;
            std::printf("RT SHaRC: required Vulkan features unavailable, keeping original cache\n");
            return false;
        }
        const auto device = instance.GetDevice();
        const auto layout = *path_pipeline_layout;
        // Build every consumer before handing over the old cache allocation. The main query
        // is built last so partial pipeline creation can never select a mixed set of readers.
        if (shared) {
            failed = !passes.update.Get(device, layout, RT_SHARC_SHARED_UPDATE_COMP) ||
                     !passes.resolve.Get(device, layout, RT_SHARC_SHARED_RESOLVE_COMP) ||
                     !sharc.close.Get(device, layout, RT_SHARC_SHARED_CLOSE_COMP) ||
                     !sharc.cell.Get(device, *reflect_pipeline_layout, RT_SHARC_SHARED_REFLECT_COMP) ||
                     !sharc.composite.Get(device, *reflect_final_pipeline_layout,
                                          RT_SHARC_SHARED_FINAL_COMP) ||
                     !sharc.mirror.Get(device, *mirror_pipeline_layout, RT_SHARC_SHARED_MIRROR_COMP) ||
                     !sharc.water.Get(device, *water_surface_pipeline_layout, RT_SHARC_SHARED_WATER_COMP) ||
                     !sharc.air.Get(device, *fog_air_pipeline_layout, RT_SHARC_SHARED_AIR_COMP) ||
                     !query.Get(device, layout,
                                probing ? std::span<const u32>{RT_SHARC_SHARED_PATH_PROBE_COMP}
                                        : std::span<const u32>{RT_SHARC_SHARED_PATH_COMP});
        } else {
            failed = !passes.update.Get(device, layout, RT_BOUNCE_SHARC_UPDATE_COMP) ||
                     !passes.resolve.Get(device, layout, RT_SHARC_RESOLVE_COMP) ||
                     !query.Get(device, layout,
                                probing ? std::span<const u32>{RT_BOUNCE_PATH_SHARC_PROBE_COMP}
                                        : std::span<const u32>{RT_BOUNCE_PATH_SHARC_COMP});
        }
        if (failed) {
            std::printf("RT SHaRC: pipeline unavailable, keeping original cache\n");
            return false;
        }
    }
    if (shared && (!cache_entries->address || cache_entries->address % 16 != 0)) {
        std::printf("RT SHaRC: invalid shared cache address, keeping original cache\n");
        failed = true;
        return false;
    }
    if (!shared && !sharc.storage) {
        // One 64-bit key and two 16-byte records per slot with the SDK's default RGB packing.
        constexpr vk::DeviceSize bytes = sizeof(SharcHeader) + vk::DeviceSize(CacheSlots) * 40;
        auto storage = RtBuffer::Create(instance, bytes, vk::BufferUsageFlagBits::eTransferDst,
                                        RtBuffer::Memory::Device);
        if (!storage || !storage->address || storage->address % 16 != 0) {
            sharc.failed = true;
            std::printf("RT SHaRC: cache allocation failed, keeping original cache\n");
            return false;
        }
        sharc.storage = std::move(storage);
        clear = true;
        std::printf("RT SHaRC: diffuse cache allocated (%u slots, %llu MiB)\n", CacheSlots,
                    static_cast<unsigned long long>(bytes >> 20));
    }

    // Finish earlier reads before updating the camera or repurposing the original storage.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite |
                         vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer |
                        vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderRead |
                         vk::AccessFlagBits2::eShaderWrite,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const u32 bounces = u32(frame.params[2]);
    clear |= sharc.shared != shared || sharc.frame + 1 != frame.frame || sharc.bounces != bounces;
    const std::array<float, 4> camera{frame.inv_view[3], frame.inv_view[7], frame.inv_view[11]};
    const auto& storage = shared ? cache_entries : sharc.storage;
    const u32 slots = shared ? SharedSlots : CacheSlots;
    const u64 keys = storage->address + sizeof(SharcHeader);
    const SharcHeader header{keys, keys + 8ull * slots, keys + 24ull * slots,
                             slots, frame.frame, camera, clear ? camera : sharc.camera};
    cmd.updateBuffer(storage->buffer, 0, sizeof(header), &header);
    if (clear) {
        cmd.fillBuffer(storage->buffer, sizeof(header), VK_WHOLE_SIZE, 0u);
    }
    sharc.camera = camera;
    sharc.frame = frame.frame;
    sharc.bounces = bounces;
    return true;
}
#endif

struct RtBounce::CutoutState {
    Rt::CutoutPlan plan;
    std::unique_ptr<RtBuffer> masks;
    SamplingPass bake, trace, moon_trace;
    bool unavailable{};
};

bool RtBounce::PrepareCutouts(vk::CommandBuffer cmd, const Options& options,
                              const vk::DescriptorBufferInfo& alpha,
                              const vk::DescriptorImageInfo& textures) {
    using Plan = Rt::CutoutPlan;
    static_assert(Plan::Entries == 16384 && Plan::AlphaVertices == RtGeometryCache::AlphaVertices);
    static_assert(Plan::WorldRingVertices == RtGeometryCache::WorldRingVertices);
    if (!options.cutout_geometry || !options.cutout_textures) {
        return false;
    }
    const auto* layers = options.cutout_textures->CopiedLayers(options.cache_generation);
    if (!layers || layers->none()) {
        return false;
    }
    if (!cutouts) {
        cutouts = std::make_unique<CutoutState>();
    }
    auto& state = *cutouts;
    if (state.unavailable) {
        return false;
    }
    const vk::Pipeline pipeline = state.bake.Get(instance.GetDevice(), *path_pipeline_layout,
                                                RT_CUTOUT_MASK_COMP);
    if (!pipeline) {
        return false;
    }
    if (!state.masks) {
        constexpr auto bytes = sizeof(Plan::Row) * (Plan::Entries + Plan::Capacity);
        state.masks = RtBuffer::Create(instance, bytes, vk::BufferUsageFlagBits::eTransferDst,
                                       RtBuffer::Memory::Device);
        if (!state.masks) {
            state.unavailable = true;
            std::printf("RT cutouts: mask allocation failed, keeping full alpha tests\n");
            return false;
        }
    }
    auto& plan = state.plan;
    if (!plan.Update(options.cutout_geometry->Entries(), options.cache_generation, *layers)) {
        return true;
    }

    // A reused entry must lose its old mask before any ray can see the new triangles.
    // Finish earlier reads before replacing the table or reusing space after an area change.
    const RtProfileScope stage{"RT cutouts: prepare"};
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite |
                         vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderRead |
                         vk::AccessFlagBits2::eShaderWrite,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    // vkCmdUpdateBuffer takes up to 64 KiB. The shader writes disjoint rows after this header.
    constexpr size_t chunk = 65536;
    static_assert(sizeof(plan.table) == 2 * chunk);
    for (size_t offset = 0; offset < sizeof(plan.table); offset += chunk) {
        cmd.updateBuffer(state.masks->buffer, offset, chunk,
                         reinterpret_cast<const u8*>(plan.table.data()) + offset);
    }
    if (!plan.jobs.empty()) {
        const vk::DescriptorBufferInfo output{state.masks->buffer, 0, VK_WHOLE_SIZE};
        const std::array writes = {
            vk::WriteDescriptorSet{.dstBinding = 33, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &alpha},
            vk::WriteDescriptorSet{.dstBinding = 34, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                   .pImageInfo = &textures},
            vk::WriteDescriptorSet{.dstBinding = 75, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &output},
        };
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *path_pipeline_layout, 0, writes);
        for (const auto& job : plan.jobs) {
            const std::array push{job.entry, job.first, job.base, job.vertices};
            cmd.pushConstants(*path_pipeline_layout, vk::ShaderStageFlagBits::eCompute,
                              0, sizeof(push), push.data());
            cmd.dispatch(job.count, 1, 1);
        }
    }
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    return true;
}
#endif

// The main and reflection passes still use inline queries. Only the ray generation group
// needs a shader binding table record, since the queries handle all hits and misses.
struct RtBounce::RaygenPipelines {
    struct Pass {
        vk::UniquePipeline pipeline;
        std::unique_ptr<RtBuffer> table;
        vk::StridedDeviceAddressRegionKHR record{};
        bool failed = false;
    };
    vk::UniqueDescriptorSetLayout descriptors;
    vk::UniquePipelineLayout layout;
    vk::PhysicalDeviceRayTracingPipelinePropertiesKHR limits;
#ifndef BB_PT_PUBLIC
    Pass raygen;
    Pass reordered;
    std::span<const u32> plain_code, ser_code;
    bool reorder_compiled = false;

    bool Init(const Instance& instance, std::span<const vk::DescriptorSetLayoutBinding> bindings,
              std::span<const u32> plain, std::span<const u32> ser) {
        plain_code = plain;
        ser_code = ser;
        // Older shader compilers emit the plain module for both variants.
        reorder_compiled = !std::ranges::equal(plain, ser);
        return Init(instance, bindings);
    }
#endif

    bool Init(const Instance& instance, std::span<const vk::DescriptorSetLayoutBinding> bindings) {
        auto device = instance.GetDevice();
        limits = instance.GetPhysicalDevice()
                     .getProperties2<vk::PhysicalDeviceProperties2,
                                     vk::PhysicalDeviceRayTracingPipelinePropertiesKHR>()
                     .get<vk::PhysicalDeviceRayTracingPipelinePropertiesKHR>();
        std::vector<vk::DescriptorSetLayoutBinding> ray_bindings(bindings.begin(), bindings.end());
        for (auto& binding : ray_bindings) {
            binding.stageFlags = vk::ShaderStageFlagBits::eRaygenKHR;
        }
        auto set = device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(ray_bindings.size()),
            .pBindings = ray_bindings.data(),
        });
        if (set.result != vk::Result::eSuccess) {
            return false;
        }
        descriptors = std::move(set.value);
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eRaygenKHR,
                                          .size = sizeof(PassPush)};
        auto pl = device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*descriptors,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
        if (pl.result != vk::Result::eSuccess) {
            return false;
        }
        layout = std::move(pl.value);
        return true;
    }

    bool Build(const Instance& instance, Pass& pass, std::span<const u32> code) {
        const auto device = instance.GetDevice();
        auto module = device.createShaderModuleUnique({.codeSize = code.size_bytes(),
                                                        .pCode = code.data()});
        if (module.result != vk::Result::eSuccess) {
            return false;
        }
        const vk::PipelineShaderStageCreateInfo stage{
            .stage = vk::ShaderStageFlagBits::eRaygenKHR, .module = *module.value, .pName = "main"};
        const vk::RayTracingShaderGroupCreateInfoKHR group{
            .type = vk::RayTracingShaderGroupTypeKHR::eGeneral,
            .generalShader = 0,
            .closestHitShader = VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR,
        };
        auto result = device.createRayTracingPipelineKHRUnique({}, {}, {
            .stageCount = 1,
            .pStages = &stage,
            .groupCount = 1,
            .pGroups = &group,
            .maxPipelineRayRecursionDepth = 1,
            .layout = *layout,
        });
        if (result.result != vk::Result::eSuccess) {
            return false;
        }
        // The record's stride and the table's base address have independent alignments.
        const vk::DeviceSize align = limits.shaderGroupHandleAlignment;
        const vk::DeviceSize stride = (limits.shaderGroupHandleSize + align - 1) & ~(align - 1);
        const vk::DeviceSize mask = limits.shaderGroupBaseAlignment - 1;
        auto table = RtBuffer::Create(instance, stride + mask,
                                      vk::BufferUsageFlagBits::eShaderBindingTableKHR,
                                      RtBuffer::Memory::Upload);
        if (!table) {
            return false;
        }
        const auto address = (table->address + mask) & ~mask;
        auto* record = static_cast<u8*>(table->mapped) + (address - table->address);
        if (device.getRayTracingShaderGroupHandlesKHR(*result.value, 0, 1,
                                                      limits.shaderGroupHandleSize, record) !=
            vk::Result::eSuccess) {
            return false;
        }
        pass.record = vk::StridedDeviceAddressRegionKHR{address, stride, stride};
        pass.table = std::move(table);
        pass.pipeline = std::move(result.value);
        return true;
    }

#ifndef BB_PT_PUBLIC
    const Pass* Get(const Instance& instance, int mode, u32 width, u32 height) {
        if ((mode != 1 && mode != 2) || u64(width) * height > limits.maxRayDispatchInvocationCount) {
            return nullptr;
        }
        const bool ser = mode == 2;
        if (ser && (!reorder_compiled || !instance.SupportsShaderReordering())) {
            return nullptr;
        }
        auto& pass = ser ? reordered : raygen;
        if (!pass.pipeline && !pass.failed) {
            pass.failed = !Build(instance, pass, ser ? ser_code : plain_code);
            if (pass.failed) {
                std::printf("RT ray generation: pipeline %d unavailable, using compute\n", mode);
            }
        }
        return pass.pipeline ? &pass : nullptr;
    }

#endif
    void Trace(vk::CommandBuffer cmd, const Pass& pass,
               std::span<const vk::WriteDescriptorSet> writes, const PassPush& push,
               u32 width, u32 height, bool main = false) const {
        using Stage = vk::PipelineStageFlagBits2;
        using Access = vk::AccessFlagBits2;
        // The existing barriers target compute. Make the TLAS, material images and lobe
        // choices visible to ray generation, then return the hits to the compute composite.
        const bool pixels = !main && push.step[0] != 0;
        const vk::MemoryBarrier2 before{
            .srcStageMask = pixels ? Stage::eRayTracingShaderKHR : Stage::eAllCommands,
            .srcAccessMask = Access::eMemoryWrite,
            .dstStageMask = Stage::eRayTracingShaderKHR,
            .dstAccessMask = Access::eShaderRead | Access::eShaderWrite |
                             Access::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        cmd.bindPipeline(vk::PipelineBindPoint::eRayTracingKHR, *pass.pipeline);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eRayTracingKHR, *layout, 0, writes);
        cmd.pushConstants(*layout, vk::ShaderStageFlagBits::eRaygenKHR, 0, sizeof(push), &push);
        const vk::StridedDeviceAddressRegionKHR empty{};
        cmd.traceRaysKHR(pass.record, empty, empty, empty, width, height, 1);
        if (main || pixels) {
            // The main pass fills both the close-hit queue and its indirect dispatch count.
            const vk::MemoryBarrier2 after{
                .srcStageMask = Stage::eRayTracingShaderKHR,
                .srcAccessMask = Access::eShaderWrite,
                .dstStageMask = main ? Stage::eComputeShader | Stage::eDrawIndirect
                                     : Stage::eComputeShader,
                .dstAccessMask = main ? Access::eShaderRead | Access::eShaderWrite |
                                            Access::eIndirectCommandRead
                                      : Access::eShaderRead | Access::eShaderWrite,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        }
    }
};

// Share the reach tests across each group of launch pixels. Keep subgroup operations
// in compute so the ray shader never depends on lane membership.
struct RtBounce::MainPipelines : RaygenPipelines {
    SamplingPass mask, full_mask, publish;
#ifndef BB_PT_PUBLIC
    Pass full_raygen, leaf_raygen, direct_raygen, direct_leaf_raygen;
#endif
    Pass expanded_raygen, full_expanded_raygen;
    Pass sharp_raygen, full_sharp_raygen;
    Pass later_raygen, full_later_raygen;
    std::unique_ptr<RtBuffer> counters;

    const Pass* GetMain(const Instance& instance, u32 width, u32 height, bool full, bool expanded,
                        LobeSampling lobes) {
        if (u64(width) * height > limits.maxRayDispatchInvocationCount) {
            return nullptr;
        }
        auto prepare = [&](Pass& pass, std::span<const u32> code) -> const Pass* {
            if (!pass.pipeline && !pass.failed) {
                pass.failed = !Build(instance, pass, code);
                if (pass.failed) {
                    std::printf("RT ray generation: main pipeline unavailable, using compute\n");
                }
            }
            return pass.pipeline ? &pass : nullptr;
        };
#ifndef BB_PT_PUBLIC
        if (lobes.direct_materials) {
            return lobes.leaf_direct
                       ? prepare(direct_leaf_raygen, RT_BOUNCE_DIRECT_LEAF_RAYGEN_COMP)
                       : prepare(direct_raygen, RT_BOUNCE_DIRECT_RAYGEN_COMP);
        }
        if (lobes.leaf_direct) {
            return prepare(leaf_raygen, RT_BOUNCE_LEAF_RAYGEN_COMP);
        }
#endif
        if (lobes.later_lobes) {
            return full ? prepare(full_later_raygen, RT_BOUNCE_LATER_FULL_RAYGEN_COMP)
                        : prepare(later_raygen, RT_BOUNCE_LATER_RAYGEN_COMP);
        }
        if (lobes.prioritize_sharp) {
            return full ? prepare(full_sharp_raygen, RT_BOUNCE_SHARP_FULL_RAYGEN_COMP)
                        : prepare(sharp_raygen, RT_BOUNCE_SHARP_RAYGEN_COMP);
        }
        if (!full) {
            return prepare(expanded_raygen, RT_BOUNCE_PATH_RAYGEN_EXPANDED_COMP);
        }
#ifndef BB_PT_PUBLIC
        if (!expanded) {
            return prepare(full_raygen, RT_BOUNCE_PATH_RAYGEN_FULL_COMP);
        }
#endif
        return prepare(full_expanded_raygen, RT_BOUNCE_PATH_RAYGEN_FULL_EXPANDED_COMP);
    }

    template <size_t N>
    bool Run(const Instance& instance, vk::CommandBuffer cmd, vk::PipelineLayout compute,
             const std::array<vk::WriteDescriptorSet, N>& writes, const PassPush& push,
             int mode, u32 width, u32 height, vk::DeviceSize spare, bool expanded, bool full_rate,
             LobeSampling lobes) {
        const u32 groups_x = (width + 7) / 8, groups_y = (height + 3) / 4;
        if (spare < vk::DeviceSize(groups_x) * groups_y * 8 * sizeof(u32)) {
            return false;
        }
        // Only the developer comparison pipelines can consume the legacy proposals.
#ifdef BB_PT_PUBLIC
        if (!expanded) {
            return false;
        }
        const auto* pass = GetMain(instance, width, height, full_rate, expanded, lobes);
#else
        const auto* pass = full_rate || expanded
                               ? GetMain(instance, width, height, full_rate, expanded, lobes)
                               : Get(instance, mode, width, height);
#endif
        if (!pass) {
            return false;
        }
        const auto device = instance.GetDevice();
        const auto prepare = full_rate ? full_mask.Get(device, compute, RT_BOUNCE_PATH_LAMP_MASK_FULL_COMP)
                                       : mask.Get(device, compute, RT_BOUNCE_PATH_LAMP_MASK_COMP);
        const auto report = publish.Get(device, compute, RT_PATH_STATS_COMP);
        if (!prepare || !report) {
            return false;
        }
        if (!counters) {
            counters = RtBuffer::Create(instance, StatsWords * sizeof(u32),
                                        vk::BufferUsageFlagBits::eTransferDst,
                                        RtBuffer::Memory::Device);
        }
        if (!counters) {
            return false;
        }

        // Publish exceptional values and cache counts once. The ray shader never
        // increments the CPU-visible statistics block directly.
        const vk::DescriptorBufferInfo local{counters->buffer, 0, VK_WHOLE_SIZE};
        auto descriptors = writes;
        auto stats = std::ranges::find(descriptors, 10u, &vk::WriteDescriptorSet::dstBinding);
        if (stats == descriptors.end()) {
            return false;
        }
        std::array publish_writes{*stats, *stats};
        publish_writes[1].dstBinding = 75;
        publish_writes[1].pBufferInfo = &local;
        stats->pBufferInfo = &local;
        {
            const RtProfileScope scope{"RT path: shared lamp lists"};
            // The frame's compute-to-transfer barrier orders the previous statistics read.
            cmd.fillBuffer(counters->buffer, 0, VK_WHOLE_SIZE, 0u);
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, prepare);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, compute, 0, writes);
            cmd.pushConstants(compute, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            cmd.dispatch(groups_x, groups_y, 1);
        }
        {
            const RtProfileScope scope{"RT path: ray generation"};
            Trace(cmd, *pass, descriptors, push, width, height, true);
        }
        {
            const RtProfileScope scope{"RT path: publish counters"};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, report);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, compute, 0, publish_writes);
            cmd.dispatch(1, 1, 1);
        }
        return true;
    }
};

RtBounce::RtBounce(const Instance& instance_, Scheduler& scheduler_,
                   VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_images{instance_, scheduler_, texture_cache_, runtime_} {
    if (!instance.IsRayPositionFetchSupported()) {
        problem = "Needs ray position fetch (VK_KHR_ray_tracing_position_fetch), which this GPU "
                  "or driver lacks.";
        std::printf("RT bounce: off (no VK_KHR_ray_tracing_position_fetch)\n");
        return;
    }
    const auto device = instance.GetDevice();
    const bool capture_stats = instance.IsPipelineExecutableInfoSupported();
    const auto build = [&](std::span<const vk::DescriptorSetLayoutBinding> bindings,
                           u32 push_size, std::span<const u32> code,
                           vk::UniqueDescriptorSetLayout& layout, vk::UniquePipelineLayout& pl,
                           vk::UniquePipeline& out, bool push_descriptors = true) {
        layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = push_descriptors ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                                      : vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = push_size};
        pl = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(code, device);
        out = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .flags = capture_stats ? vk::PipelineCreateFlagBits::eCaptureStatisticsKHR
                                           : vk::PipelineCreateFlags{},
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *pl,
                }));
        device.destroyShaderModule(module);
    };
    using Type = vk::DescriptorType;
    const std::array trace_bindings = {
        Binding(0, Type::eStorageBuffer), Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage),  Binding(3, Type::eAccelerationStructureKHR),
        Binding(4, Type::eStorageBuffer),   Binding(8, Type::eStorageBuffer),
        Binding(9, Type::eStorageBuffer),   Binding(10, Type::eStorageBuffer),
        Binding(15, Type::eStorageBuffer),  Binding(16, Type::eStorageBuffer),
        Binding(24, Type::eStorageBuffer),  Binding(29, Type::eStorageBuffer),
        Binding(30, Type::eCombinedImageSampler),
        Binding(33, Type::eStorageBuffer), Binding(34, Type::eCombinedImageSampler),
        Binding(35, Type::eStorageBuffer),
    };
    const std::array cache_bindings = {
        Binding(0, Type::eStorageBuffer),   Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage),    Binding(3, Type::eAccelerationStructureKHR),
        Binding(8, Type::eStorageBuffer),   Binding(9, Type::eStorageBuffer),
        Binding(10, Type::eStorageBuffer),  Binding(15, Type::eStorageBuffer),
        Binding(16, Type::eStorageBuffer),  Binding(24, Type::eStorageBuffer),
        Binding(29, Type::eStorageBuffer),  Binding(30, Type::eCombinedImageSampler),
        Binding(33, Type::eStorageBuffer), Binding(34, Type::eCombinedImageSampler),
        Binding(35, Type::eStorageBuffer),  Binding(58, Type::eStorageBuffer),
    };
    const std::array capture_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(1, Type::eSampledImage),
        Binding(9, Type::eStorageBuffer),
        Binding(11, Type::eSampledImage),
        Binding(25, Type::eStorageBuffer),
        Binding(27, Type::eStorageBuffer),
        Binding(42, Type::eStorageBuffer),
    };
    const std::array eye_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(9, Type::eStorageBuffer),
        Binding(12, Type::eStorageBuffer),
        Binding(31, Type::eStorageBuffer),
        Binding(32, Type::eStorageBuffer),
        Binding(42, Type::eStorageBuffer),
    };
    const std::array pre_effects_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(11, Type::eSampledImage),
        Binding(32, Type::eStorageBuffer),
    };
    build(pre_effects_bindings, sizeof(PassPush), RT_BOUNCE_PRE_EFFECTS_COMP, pre_effects_layout,
          pre_effects_pipeline_layout, pre_effects_pipeline);
    // "The game's own fog": scales the fog amounts in the copy of the game's fog table
    // (ScaleGameFog).
    const std::array fog_scale_bindings = {Binding(0, Type::eStorageBuffer)};
    build(fog_scale_bindings, sizeof(FogScalePush), RT_FOG_SCALE_COMP, fog_scale_layout,
          fog_scale_pipeline_layout, fog_scale_pipeline);
    const std::array particle_volume_bindings = {
        Binding(43, Type::eStorageBuffer), Binding(44, Type::eStorageBuffer),
        Binding(45, Type::eStorageBuffer), Binding(46, Type::eStorageBuffer),
        Binding(10, Type::eStorageBuffer), Binding(49, Type::eStorageBuffer),
        Binding(51, Type::eStorageBuffer), Binding(52, Type::eStorageBuffer),
        Binding(53, Type::eStorageBuffer),
    };
    build(particle_volume_bindings, sizeof(PassPush), RT_BOUNCE_PARTICLE_VOLUME_COMP,
          particle_volume_layout, particle_volume_pipeline_layout, particle_volume_pipeline);
    const std::array apply_bindings = {
        Binding(0, Type::eCombinedImageSampler),
        Binding(1, Type::eStorageImage),
        Binding(12, Type::eStorageBuffer),
        Binding(13, Type::eStorageImage),
        Binding(14, Type::eStorageBuffer),
        Binding(15, Type::eStorageBuffer),
        Binding(16, Type::eStorageBuffer),
        Binding(17, Type::eStorageBuffer),
    };
    glare_sampler = Check(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    const std::array temporal_bindings = {
        Binding(0, Type::eStorageBuffer), Binding(1, Type::eSampledImage),
        Binding(4, Type::eStorageBuffer), Binding(5, Type::eStorageBuffer),
        Binding(6, Type::eStorageBuffer), Binding(22, Type::eStorageBuffer),
        Binding(71, Type::eSampledImage),
    };
    const std::array blur_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(4, Type::eStorageBuffer),
        Binding(5, Type::eStorageBuffer),
    };
    build(temporal_bindings, sizeof(PassPush), RT_BOUNCE_TEMPORAL_COMP, temporal_layout,
          temporal_pipeline_layout, temporal_pipeline);
    build(blur_bindings, sizeof(PassPush), RT_BOUNCE_BLUR_COMP, blur_layout,
          blur_pipeline_layout, blur_pipeline);
    build(capture_bindings, sizeof(PassPush), RT_BOUNCE_CAPTURE_COMP, capture_layout,
          capture_pipeline_layout, capture_pipeline);
    build(eye_bindings, sizeof(EyePush), RT_BOUNCE_EYE_COMP, eye_layout, eye_pipeline_layout,
          eye_pipeline);
    build(apply_bindings, sizeof(ExposurePush), RT_EXPOSURE_COMP, apply_layout,
          apply_pipeline_layout, apply_pipeline);
    build(cache_bindings, sizeof(PassPush), RT_BOUNCE_CACHE_COMP, cache_layout,
          cache_pipeline_layout, cache_pipeline);
    build(cache_bindings, sizeof(PassPush), RT_BOUNCE_CACHE_UPDATE_COMP, cache_update_layout,
          cache_update_pipeline_layout, cache_update_pipeline);
    const std::array material_bindings = {
        Binding(0, Type::eStorageBuffer),  Binding(1, Type::eSampledImage),
        Binding(17, Type::eSampledImage),  Binding(18, Type::eSampledImage),
        Binding(19, Type::eSampledImage),  Binding(20, Type::eSampledImage),
        Binding(21, Type::eSampledImage),  Binding(22, Type::eStorageBuffer),
    };
    build(material_bindings, sizeof(PassPush), RT_BOUNCE_MATERIAL_COMP, material_layout,
          material_pipeline_layout, material_pipeline);
    const std::array reflect_bindings = {
        Binding(0, Type::eStorageBuffer),  Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage),   Binding(3, Type::eAccelerationStructureKHR),
        Binding(4, Type::eStorageBuffer),  Binding(8, Type::eStorageBuffer),
        Binding(9, Type::eStorageBuffer),  Binding(10, Type::eStorageBuffer),
        Binding(15, Type::eStorageBuffer), Binding(16, Type::eStorageBuffer),
        Binding(17, Type::eSampledImage),  Binding(18, Type::eSampledImage),
        Binding(19, Type::eSampledImage),  Binding(22, Type::eStorageBuffer),
        Binding(24, Type::eStorageBuffer),
        Binding(29, Type::eStorageBuffer), Binding(30, Type::eCombinedImageSampler),
        Binding(33, Type::eStorageBuffer), Binding(34, Type::eCombinedImageSampler),
        Binding(35, Type::eStorageBuffer),
        Binding(36, Type::eStorageBuffer),
        Binding(31, Type::eStorageBuffer), Binding(39, Type::eStorageBuffer),
        Binding(72, Type::eStorageBuffer),
    };
    build(reflect_bindings, sizeof(PassPush), RT_BOUNCE_REFLECT_COMP, reflect_layout,
          reflect_pipeline_layout, reflect_pipeline);
#ifndef BB_PT_PUBLIC
    if (instance.SupportsRayGeneration()) {
        auto pipelines = std::make_unique<RaygenPipelines>();
        if (pipelines->Init(instance, reflect_bindings, RT_BOUNCE_REFLECT_RAYGEN_COMP,
                            RT_BOUNCE_REFLECT_SER_COMP)) {
            reflection_pipelines = std::move(pipelines);
        } else {
            std::printf("RT reflections: ray generation layout unavailable, using compute\n");
        }
    }
#endif
    const std::array reflect_final_bindings = {
        Binding(0, Type::eStorageBuffer),  Binding(1, Type::eSampledImage),
        Binding(4, Type::eStorageBuffer),  Binding(7, Type::eStorageImage),
        Binding(17, Type::eSampledImage),  Binding(18, Type::eSampledImage),
        Binding(19, Type::eSampledImage),  Binding(22, Type::eStorageBuffer),
        Binding(23, Type::eStorageImage),  Binding(3, Type::eAccelerationStructureKHR),
        Binding(2, Type::eSampledImage),
        Binding(8, Type::eStorageBuffer),  Binding(9, Type::eStorageBuffer),
        Binding(10, Type::eStorageBuffer), Binding(15, Type::eStorageBuffer),
        Binding(16, Type::eStorageBuffer), Binding(24, Type::eStorageBuffer),
        Binding(27, Type::eStorageBuffer), Binding(29, Type::eStorageBuffer),
        Binding(30, Type::eCombinedImageSampler),
        Binding(33, Type::eStorageBuffer), Binding(34, Type::eCombinedImageSampler),
        Binding(35, Type::eStorageBuffer), Binding(31, Type::eStorageBuffer),
        Binding(36, Type::eStorageBuffer), Binding(39, Type::eStorageBuffer),
        Binding(32, Type::eStorageBuffer),
        // The specular hit distance: REFLECT's buffer per cell and the image per scene pixel.
        // Of the passes built on these bindings below, only the water surface binds one (the
        // image); the other shaders use neither.
        Binding(72, Type::eStorageBuffer), Binding(73, Type::eStorageImage),
    };
    std::vector<vk::DescriptorSetLayoutBinding> main_bindings(reflect_final_bindings.begin(),
                                                              reflect_final_bindings.end());
    main_bindings.push_back(Binding(71, Type::eSampledImage));
    main_bindings.push_back(Binding(83, Type::eStorageBuffer));
    main_bindings.push_back(Binding(84, Type::eStorageBuffer));
    build(main_bindings, sizeof(PassPush), RT_BOUNCE_REFLECT_FINAL_COMP,
          reflect_final_layout, reflect_final_pipeline_layout, reflect_final_pipeline);
    // Path-traced water reflections: REFLECT_FINAL's inputs plus the game's mirror picture (41).
    std::vector<vk::DescriptorSetLayoutBinding> mirror_bindings(reflect_final_bindings.begin(),
                                                                reflect_final_bindings.end());
    mirror_bindings.push_back(Binding(41, Type::eStorageImage));
    build(mirror_bindings, sizeof(PassPush), RT_BOUNCE_MIRROR_COMP, mirror_layout,
          mirror_pipeline_layout, mirror_pipeline);
    // The path-traced water surface: the same inputs, with the picture as binding 41 and the
    // game's fog table as binding 42 (NoteFogTable).
    std::vector<vk::DescriptorSetLayoutBinding> water_bindings = mirror_bindings;
    water_bindings.push_back(Binding(42, Type::eStorageBuffer));
    // The late layouts can exceed the device's push descriptor limit. Count every
    // binding in each layout because allocation reserves space even for unused bindings.
    const auto late_pool_sizes = [](
        std::span<const vk::DescriptorSetLayoutBinding> bindings) {
        std::vector<vk::DescriptorPoolSize> sizes;
        for (const auto& binding : bindings) {
            const auto size = std::ranges::find(sizes, binding.descriptorType,
                                                &vk::DescriptorPoolSize::type);
            if (size == sizes.end()) {
                sizes.push_back({binding.descriptorType, binding.descriptorCount});
            } else {
                size->descriptorCount += binding.descriptorCount;
            }
        }
        return sizes;
    };
    // The water surface alone takes Ray Reconstruction's diffuse albedo guide as binding 76.
    std::vector<vk::DescriptorSetLayoutBinding> water_surface_bindings = water_bindings;
    water_surface_bindings.push_back(Binding(76, Type::eStorageImage));
    // Bindings 77 and 78: the picture after and before the game's layer draws under the water
    // (CopyWaterLayer).
    water_surface_bindings.push_back(Binding(77, Type::eSampledImage));
    water_surface_bindings.push_back(Binding(78, Type::eSampledImage));
    // Binding 80 is the scene immediately before the forward water batch.
    water_surface_bindings.push_back(Binding(80, Type::eSampledImage));
    // Binding 85 is the water's original tint fade, with full-precision tint in developer builds.
    water_surface_bindings.push_back(Binding(85, Type::eSampledImage));
    water_surface_pool_sizes = late_pool_sizes(water_surface_bindings);
    build(water_surface_bindings, sizeof(PassPush), RT_BOUNCE_WATER_SURFACE_COMP,
          water_surface_layout, water_surface_pipeline_layout, water_surface_pipeline,
          water_surface_pool_sizes.empty());
    // Volumetric fog: the water pass's inputs plus
    //   43, 44, 51  the mist light volume: its header, its light, the sprites' presence
    //   47, 48, 54  the froxels: last frame's, this frame's, the integrated columns
    //   50          the parameters
    //   53, 55, 52  FOG_SHAPE's presence: the sprites' splats and last frame's go into this
    //               frame's (the one 51 reads)
    //   56, 57      the froxels' sample counts: last frame's, this frame's
    //   58          each tile's deepest pixel and the far haze's shadowing there
    std::vector<vk::DescriptorSetLayoutBinding> fog_bindings = water_bindings;
    //   59, 60      relit smoke's froxel marks and the smoothed froxels it reads
    //   61, 62      relit smoke's own fog
    //   63          the density grid of the fog's own shadow
    //   64-69       the fog's flow: the air's velocity, how far it carried the fog, what fills
    //               the cells, the pressure solve, the second carry, what bodies pushed aside
    //               on the ground
    //   70          the ground mist
    //   79-81       the air's light, its pass's state and the cells due a ray
    //   82          the window lights' beam maps
    for (const u32 binding : {43u, 44u, 47u, 48u, 50u, 51u, 52u, 53u, 54u, 55u, 56u, 57u, 58u,
                              59u, 60u, 61u, 62u, 63u, 64u, 65u, 66u, 67u, 68u, 69u, 70u, 79u,
                              80u, 81u, 82u}) {
        fog_bindings.push_back(Binding(binding, Type::eStorageBuffer));
    }
    fog_pool_sizes = late_pool_sizes(fog_bindings);
    const bool push_fog_descriptors = fog_pool_sizes.empty();
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_SHAPE_COMP, fog_shape_layout,
          fog_shape_pipeline_layout, fog_shape_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_VOLUME_COMP, fog_volume_layout,
          fog_volume_pipeline_layout, fog_volume_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_INTEGRATE_COMP, fog_integrate_layout,
          fog_integrate_pipeline_layout, fog_integrate_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_TILES_COMP, fog_tiles_layout,
          fog_tiles_pipeline_layout, fog_tiles_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_SHADE_COMP, fog_shade_layout,
          fog_shade_pipeline_layout, fog_shade_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_FLOW_COMP, fog_flow_layout,
          fog_flow_pipeline_layout, fog_flow_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_AIR_COMP, fog_air_layout,
          fog_air_pipeline_layout, fog_air_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_BEAMS_COMP, fog_beams_layout,
          fog_beams_pipeline_layout, fog_beams_pipeline, push_fog_descriptors);
    build(fog_bindings, sizeof(PassPush), RT_BOUNCE_FOG_APPLY_COMP, fog_apply_layout,
          fog_apply_pipeline_layout, fog_apply_pipeline, push_fog_descriptors);
    const std::array albedo_debug_bindings = {
        Binding(0, Type::eStorageBuffer),  Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage),   Binding(3, Type::eAccelerationStructureKHR),
        Binding(7, Type::eStorageImage),   Binding(10, Type::eStorageBuffer),
        Binding(29, Type::eStorageBuffer), Binding(30, Type::eCombinedImageSampler),
        Binding(33, Type::eStorageBuffer), Binding(34, Type::eCombinedImageSampler),
        Binding(35, Type::eStorageBuffer),
    };
    build(albedo_debug_bindings, sizeof(PassPush), RT_BOUNCE_ALBEDO_DEBUG_COMP,
          albedo_debug_layout, albedo_debug_pipeline_layout, albedo_debug_pipeline);
    const std::array learn_bindings = {
        Binding(0, Type::eStorageBuffer),  Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage),   Binding(3, Type::eAccelerationStructureKHR),
        Binding(10, Type::eStorageBuffer), Binding(29, Type::eStorageBuffer),
        Binding(30, Type::eCombinedImageSampler), Binding(33, Type::eStorageBuffer),
        Binding(34, Type::eCombinedImageSampler), Binding(35, Type::eStorageBuffer),
    };
    build(learn_bindings, sizeof(PassPush), RT_BOUNCE_LEARN_COMP, learn_layout,
          learn_pipeline_layout, learn_pipeline);
    // Path tracing (docs/RT_SHADOWS.md, "Path tracing"): TRACE's inputs plus the G-buffer
    // normal. Its accumulation, spatial filter and final pass are built further down.
    std::vector<vk::DescriptorSetLayoutBinding> path_bindings(trace_bindings.begin(),
                                                              trace_bindings.end());
    path_bindings.push_back(Binding(17, Type::eSampledImage));
    // Path-traced specular: the G-buffer gloss and specular colour, and the raw specular output.
    path_bindings.push_back(Binding(18, Type::eSampledImage));
    path_bindings.push_back(Binding(19, Type::eSampledImage));
    path_bindings.push_back(Binding(38, Type::eStorageBuffer));
    // The path probe: the probed pixel's shadow rays (ReportPathProbe).
    path_bindings.push_back(Binding(40, Type::eStorageBuffer));
    // The list of close hits that TRACE PATH fills for PATH_CLOSE.
    path_bindings.push_back(Binding(74, Type::eStorageBuffer));
    // Scratch for the selected trace variant (timeline, bounce guides, masks or SHaRC header).
    path_bindings.push_back(Binding(75, Type::eStorageBuffer));
    path_bindings.push_back(Binding(79, Type::eSampledImage));
#ifdef BB_NRD
    // Only the adaptive trace reads last frame's depth, normal and diffuse SH pair.
    for (u32 binding = 86; binding <= 89; ++binding) {
        path_bindings.push_back(Binding(binding, Type::eSampledImage));
    }
#endif
#ifndef BB_PT_PUBLIC
    // RR keeps its own geometry and light moments in a buffer, independent of the NRD textures.
    path_bindings.push_back(Binding(90, Type::eStorageBuffer));
    // ReSTIR GI reads the previous reservoir at 90 and writes the next at 91.
    path_bindings.push_back(Binding(91, Type::eStorageBuffer));
#endif
    build(path_bindings, sizeof(PassPush), RT_BOUNCE_PATH_COMP, path_layout, path_pipeline_layout,
          path_pipeline);
    // Each mask workgroup must be exactly one subgroup, with one writer per lamp list.
    if (instance.SupportsRayGeneration() && instance.SubgroupSize() == 32) {
        auto pipelines = std::make_unique<MainPipelines>();
#ifdef BB_PT_PUBLIC
        if (pipelines->Init(instance, path_bindings)) {
#else
        if (pipelines->Init(instance, path_bindings, RT_BOUNCE_PATH_RAYGEN_COMP,
                            RT_BOUNCE_PATH_SER_COMP)) {
#endif
            main_pipelines = std::move(pipelines);
        }
    }
    if (capture_stats) {
        ReportPipelineStats(device, *path_pipeline, "path trace");
        ReportPipelineStats(device, *cache_pipeline, "radiance cache");
        ReportPipelineStats(device, *cache_update_pipeline, "radiance cache update");
        ReportPipelineStats(device, *reflect_pipeline, "reflect cells");
        ReportPipelineStats(device, *reflect_final_pipeline, "reflect final");
        if (fog_volume_pipeline) {
            ReportPipelineStats(device, *fog_volume_pipeline, "fog froxels");
        }
    }
    // Close hits (docs/RT_SHADOWS.md, "Close bounces"): a second pass continues the paths TRACE
    // PATH listed at a close first hit. BB_RT_CLOSE_QUEUE=0 continues them in place (the A/B
    // switch); 2 does both and counts the pixels where the two results differ.
    if (const char* env = std::getenv("BB_RT_CLOSE_QUEUE"); !env || env[0] != '0') {
        path_close_check = env && env[0] == '2';
        if (path_close_check) {
            std::printf("RT path: close hits: comparing the listed paths with the same paths "
                        "in place (BB_RT_CLOSE_QUEUE=2)\n");
        }
        const auto module = CompileSPV(RT_BOUNCE_PATH_CLOSE_COMP, device);
        path_close_pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .flags = capture_stats ? vk::PipelineCreateFlagBits::eCaptureStatisticsKHR
                                           : vk::PipelineCreateFlags{},
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *path_pipeline_layout,
                }));
        device.destroyShaderModule(module);
        if (capture_stats) {
            ReportPipelineStats(device, *path_close_pipeline, "path trace: close hits");
        }
    } else {
        std::printf("RT path: close hits go on in place (BB_RT_CLOSE_QUEUE=0)\n");
    }
    if (const char* env = std::getenv("BB_RT_MIRROR_DEBUG"); env && std::atoi(env) != 0) {
        std::printf("RT water: BB_RT_MIRROR_DEBUG=1: the game's mirror view is written magenta "
                    "where the pass traces it\n");
    }
    // BB_RT_TIMING=1 (docs/RT_SHADOWS.md, "Performance"): a variant of the trace pass that
    // times its parts with the shader clock (ReportPathTiming).
    if (const char* env = std::getenv("BB_RT_TIMING"); env && std::atoi(env) != 0) {
        if (instance.IsShaderSubgroupClockSupported()) {
            const auto module = CompileSPV(RT_BOUNCE_PATH_TIMING_COMP, device);
            path_timing_pipeline = Check(device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = module,
                                  .pName = "main"},
                        .layout = *path_pipeline_layout,
                    }));
            device.destroyShaderModule(module);
            std::printf("RT path: timing its parts (BB_RT_TIMING)\n");
        } else {
            std::printf("RT path: BB_RT_TIMING needs VK_KHR_shader_clock (subgroup clock)\n");
        }
    }
    // BB_RT_PATH_TEST (PathTest* in rt_bounce_flags.h): cost tests that skip parts on every pixel.
    if (const char* env = std::getenv("BB_RT_PATH_TEST"); env) {
        path_test = u32(std::strtoul(env, nullptr, 0)) &
                    (PathTestNoBounce | PathTestNoDirect | PathTestNoLeafBack |
                     PathTestHalfLayout | PathTestNoMoonRay);
        std::printf("RT path: test %u (BB_RT_PATH_TEST):%s%s%s%s%s\n", path_test,
                    path_test & PathTestNoBounce ? " no bounce" : "",
                    path_test & PathTestNoDirect ? " no direct light" : "",
                    path_test & PathTestNoLeafBack ? " no leaf back sides" : "",
                    path_test & PathTestHalfLayout ? " half-rate layout" : "",
                    path_test & PathTestNoMoonRay ? " no moon shadow rays" : "");
    }
    // BB_RT_PATH_VARIANT (cost tests): builds both variants and reports their registers. 1 runs
    // the trace pass with the bounce compiled out, 2 with the direct light; 3 only reports.
    if (const char* env = std::getenv("BB_RT_PATH_VARIANT"); env && std::atoi(env) > 0) {
        const int which = std::atoi(env);
        const auto variant = [&](std::span<const u32> code, const char* name) {
            const auto module = CompileSPV(code, device);
            auto pipeline = Check(device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .flags = capture_stats ? vk::PipelineCreateFlagBits::eCaptureStatisticsKHR
                                               : vk::PipelineCreateFlags{},
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = module,
                                  .pName = "main"},
                        .layout = *path_pipeline_layout,
                    }));
            device.destroyShaderModule(module);
            if (capture_stats) {
                ReportPipelineStats(device, *pipeline, name);
            }
            return pipeline;
        };
        auto no_bounce = variant(RT_BOUNCE_PATH_NOBOUNCE_COMP, "path trace without the bounce");
        auto no_direct = variant(RT_BOUNCE_PATH_NODIRECT_COMP, "path trace without direct light");
        if (which == 1 || which == 2) {
            path_variant_pipeline = std::move(which == 1 ? no_bounce : no_direct);
            std::printf("RT path: the trace pass without %s (BB_RT_PATH_VARIANT=%d)\n",
                        which == 1 ? "the bounce" : "direct light", which);
        }
    }
    // BB_RT_PATH_SPAN=1 (docs/RT_SHADOWS.md, "The trace pass's timeline").
    path_span = RtBuffer::Create(instance, SpanWords * sizeof(u32),
                                 vk::BufferUsageFlagBits::eTransferSrc |
                                     vk::BufferUsageFlagBits::eTransferDst,
                                 RtBuffer::Memory::Device);
    if (const char* env = std::getenv("BB_RT_PATH_SPAN"); env && std::atoi(env) != 0) {
        path_span_read = RtBuffer::Create(instance, SpanWords * sizeof(u32),
                                          vk::BufferUsageFlagBits::eTransferDst,
                                          RtBuffer::Memory::Readback);
        if (!instance.IsShaderDeviceClockSupported() || !path_span || !path_span_read) {
            std::printf("RT path: BB_RT_PATH_SPAN needs VK_KHR_shader_clock (device clock)\n");
            path_span_read.reset();
        } else {
            std::memset(path_span_read->mapped, 0, SpanWords * sizeof(u32));
            const auto module = CompileSPV(RT_BOUNCE_PATH_SPAN_COMP, device);
            path_span_pipeline = Check(device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = module,
                                  .pName = "main"},
                        .layout = *path_pipeline_layout,
                    }));
            device.destroyShaderModule(module);
            std::printf("RT path: noting the trace pass's timeline (BB_RT_PATH_SPAN)\n");
        }
    }
    const std::array path_temporal_bindings = {
        Binding(0, Type::eStorageBuffer), Binding(1, Type::eSampledImage),
        Binding(4, Type::eStorageBuffer), Binding(5, Type::eStorageBuffer),
        Binding(6, Type::eStorageBuffer), Binding(17, Type::eSampledImage),
        Binding(37, Type::eStorageBuffer), Binding(38, Type::eStorageBuffer),
    };
    build(path_temporal_bindings, sizeof(PassPush), RT_BOUNCE_PATH_TEMPORAL_COMP,
          path_temporal_layout, path_temporal_pipeline_layout, path_temporal_pipeline);
    const std::array path_filter_bindings = {
        Binding(0, Type::eStorageBuffer), Binding(1, Type::eSampledImage),
        Binding(4, Type::eStorageBuffer), Binding(5, Type::eStorageBuffer),
        Binding(17, Type::eSampledImage),
    };
    build(path_filter_bindings, sizeof(PassPush), RT_BOUNCE_PATH_FILTER_COMP, path_filter_layout,
          path_filter_pipeline_layout, path_filter_pipeline);
    const std::array path_final_bindings = {
        Binding(0, Type::eStorageBuffer), Binding(1, Type::eSampledImage),
        Binding(4, Type::eStorageBuffer), Binding(5, Type::eStorageBuffer),
        Binding(7, Type::eStorageImage),  Binding(10, Type::eStorageBuffer),
        Binding(23, Type::eStorageImage), Binding(38, Type::eStorageBuffer),
        Binding(43, Type::eStorageBuffer), Binding(46, Type::eStorageBuffer),
        Binding(49, Type::eStorageBuffer),
    };
    build(path_final_bindings, sizeof(PassPush), RT_BOUNCE_PATH_FINAL_COMP, path_final_layout,
          path_final_pipeline_layout, path_final_pipeline);
    // A 1x1 array image, cleared at first use, for binding 30 while there is no albedo array.
    {
        const VkImageCreateInfo image_info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {1, 1, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        };
        const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage raw{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &raw,
                           &no_albedo_allocation, nullptr) != VK_SUCCESS) {
            problem = "Image creation failed.";
            std::printf("RT bounce: off (image creation failed)\n");
            return;
        }
        no_albedo_image = vk::Image{raw};
        no_albedo_view = Check(device.createImageViewUnique({
            .image = no_albedo_image,
            .viewType = vk::ImageViewType::e2DArray,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        no_albedo_sampler = Check(device.createSamplerUnique({}));
    }
    const std::array sky_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(10, Type::eStorageBuffer),
        Binding(24, Type::eStorageBuffer),
        Binding(25, Type::eStorageBuffer),
    };
    build(sky_bindings, sizeof(PassPush), RT_BOUNCE_SKY_COMP, sky_layout, sky_pipeline_layout,
          sky_pipeline);
    sky_map = RtBuffer::Create(instance, (2 * SkyBins + 1) * 16,
                               vk::BufferUsageFlagBits::eTransferDst |
                                   vk::BufferUsageFlagBits::eTransferSrc,
                               RtBuffer::Memory::Device);
    sky_accum = RtBuffer::Create(instance, SkyBins * 16, vk::BufferUsageFlagBits::eTransferDst,
                                 RtBuffer::Memory::Device);
    entry_albedo = RtBuffer::Create(instance, (GlassEntries + 1) * 16,
                                    vk::BufferUsageFlagBits::eTransferDst,
                                    RtBuffer::Memory::Device);
    constexpr u32 reflect_count_words = ReflectCountStorageWords + ReflectSampleWords;
    constexpr vk::BufferUsageFlags material_usage = vk::BufferUsageFlagBits::eTransferDst;
    reflect_counts = RtBuffer::Create(instance, reflect_count_words * sizeof(u32),
                                      vk::BufferUsageFlagBits::eTransferDst |
                                          vk::BufferUsageFlagBits::eTransferSrc,
                                      RtBuffer::Memory::Device);
    material = RtBuffer::Create(instance, MaterialWords * sizeof(u32), material_usage,
                                RtBuffer::Memory::Readback);
    if (material) {
        std::memset(material->mapped, 0, MaterialWords * sizeof(u32));
    }
    path_probe = RtBuffer::Create(instance, PathProbeWords * sizeof(u32), {},
                                  RtBuffer::Memory::Readback);
    if (path_probe) {
        std::memset(path_probe->mapped, 0, PathProbeWords * sizeof(u32));
    }
    auto frame_bytes = sizeof(FrameData);
    // The tile mask follows all lamp shapes, keeping the shared frame layout unchanged.
    static_assert(MaxLights == 256 && sizeof(Rt::GlassCoverage::Tiles) == 64);
    frame_bytes += sizeof(Rt::GlassCoverage::Tiles);
#ifndef BB_PT_PUBLIC
    frame_bytes += sizeof(Rt::LampGrid::Grid);
#endif
    frame_buffer = RtBuffer::Create(instance, frame_bytes,
                                    vk::BufferUsageFlagBits::eTransferDst,
                                    RtBuffer::Memory::Device);
    no_sun_light = RtBuffer::Create(instance, RtBaked::SunLightBytes, {},
                                    RtBuffer::Memory::Readback);
    // The fog's counts lie past every word the particle shaders' smoke probe writes.
    static_assert(StatsFogFlow >= Shader::ParticleLight::ProbeSlotsWord +
                                      Shader::ParticleLight::ProbeSlotWords);
    stats = RtBuffer::Create(instance, StatsWords * sizeof(u32), {}, RtBuffer::Memory::Readback);
    if (stats) {
        RtBreadcrumbs::bounce_stats = static_cast<const volatile u32*>(stats->mapped);
        std::memset(stats->mapped, 0, StatsWords * sizeof(u32));
#ifndef BB_PT_PUBLIC
        // The hang probe (HangBegin in rt_bounce.comp): where each invocation is, in host memory.
        const char* env = std::getenv("BB_RT_HANG_PROBE");
        if (env && std::strcmp(env, "1") == 0) {
            // One word per slot, then 8 words per slot (FirstHit's ray).
            hang_probe = RtBuffer::Create(instance, (1u << 21) * 9 * sizeof(u32), {},
                                          RtBuffer::Memory::Readback);
            if (hang_probe) {
                std::memset(hang_probe->mapped, 0, (1u << 21) * 9 * sizeof(u32));
                auto* words = static_cast<u32*>(stats->mapped);
                words[80] = u32(hang_probe->address);
                words[81] = u32(hang_probe->address >> 32);
                RtBreadcrumbs::hang_words = static_cast<const volatile u32*>(hang_probe->mapped);
                std::printf("RT hang probe: on (BB_RT_HANG_PROBE=1)\n");
            }
        }
#endif
    }
    eye = RtBuffer::Create(instance, 2 * EyeStateBytes, vk::BufferUsageFlagBits::eTransferDst,
                           RtBuffer::Memory::Readback);
    exposure_histogram =
        RtBuffer::Create(instance, ExposureHistogramBytes, vk::BufferUsageFlagBits::eTransferDst,
                         RtBuffer::Memory::Device);
    local_exposure_readback = RtBuffer::Create(instance, EyeStateBytes, {},
                                               RtBuffer::Memory::Readback);
    if (!exposure_histogram) {
        std::printf("RT GI: histogram allocation failed, automatic exposure disabled\n");
    }
    // The light volume for smoke and mist. The pipeline cache bakes its address into the
    // particle shaders' variant (Shader::ParticleLight), so it lives as long as the device.
    static_assert(VolumeHeaderBytes == Shader::ParticleLight::HeaderBytes);
    static_assert(VolumeCells == RtCircularParticles::Cells && VolumeCellSize == 1.0f);
    static_assert(VolumeCount == Shader::ParticleLight::HintCellCount && VolumeCount % 32 == 0);
    particle_grid = RtBuffer::Create(instance, ParticleGridBytes,
                                     vk::BufferUsageFlagBits::eTransferDst |
                                         vk::BufferUsageFlagBits::eTransferSrc,
                                     RtBuffer::Memory::Device);
    static_assert(FroxelMarkCapacity == Shader::ParticleLight::FroxelCapacity);
    if (particle_grid) {
        Shader::ParticleLight::address = particle_grid->address;
        Shader::ParticleLight::froxel_marks_address =
            particle_grid->address + FroxelMarksOffset;
        hint_readback = RtBuffer::Create(instance, HintCellsBytes, vk::BufferUsageFlagBits::eTransferDst,
                                         RtBuffer::Memory::Readback);
        Shader::ParticleLight::hint_cells_address =
            hint_readback ? particle_grid->address + HintCellsOffset : 0;
    }
    lamp_glow = RtBuffer::Create(instance, MaxLights * 48, vk::BufferUsageFlagBits::eTransferSrc,
                                 RtBuffer::Memory::Device);
    glow_readback = RtBuffer::Create(instance, MaxLights * 48, vk::BufferUsageFlagBits::eTransferDst,
                                     RtBuffer::Memory::Readback);
    if (!frame_buffer || !no_sun_light || !stats || !eye || !sky_map || !sky_accum ||
        !entry_albedo || !lamp_glow || !glow_readback || !reflect_counts) {
        problem = "Buffer creation failed.";
        std::printf("RT bounce: off (frame buffer creation failed)\n");
        return;
    }
    std::memset(no_sun_light->mapped, 0, RtBaked::SunLightBytes);
    std::memset(stats->mapped, 0, 64 * sizeof(u32));
    std::memset(eye->mapped, 0, 2 * EyeStateBytes);
    lights.reserve(MaxFrameLights);
    std::printf("RT bounce: ready (lamp light, one bounce)\n");
}

RtBounce::~RtBounce() {
    if (eye || local_exposure_readback || hint_readback || no_albedo_image || main_pipelines
#ifndef BB_PT_PUBLIC
        || reflection_pipelines
#endif
        || fog_counters.readback || material
#ifdef BB_NRD
        || nrd_pass || nrd_reflections
#endif
        || water_color
#ifndef BB_PT_PUBLIC
        || cutouts
#endif
    ) {
        // Submit pending commands before waiting for GPU writes to mapped storage to finish.
        scheduler.Finish();
        std::scoped_lock lock{Scheduler::submit_mutex};
        const auto result = instance.GetDevice().waitIdle();
        if (result != vk::Result::eSuccess) {
            std::printf("RT bounce: device wait failed at shutdown (%s)\n",
                        vk::to_string(result).c_str());
        }
    }
    if (no_albedo_image) {
        no_albedo_view.reset();
        vmaDestroyImage(instance.GetAllocator(), VkImage(no_albedo_image), no_albedo_allocation);
    }
}

vk::Pipeline RtBounce::SamplingPass::Get(vk::Device device, vk::PipelineLayout layout,
                                         std::span<const u32> code) {
    if (failed) {
        return {};
    }
    if (!pipeline) {
        auto module = device.createShaderModuleUnique({.codeSize = code.size_bytes(),
                                                       .pCode = code.data()});
        if (module.result == vk::Result::eSuccess) {
            auto result = device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = *module.value,
                                  .pName = "main"},
                        .layout = layout,
                    });
            if (result.result == vk::Result::eSuccess) {
                pipeline = std::move(result.value);
            }
        }
        if (!pipeline) {
            failed = true;
            std::printf("RT path: optional light sampling pipeline unavailable\n");
            return {};
        }
    }
    return *pipeline;
}

#ifdef BB_NRD
void RtBounce::RetireNrdReflections() {
    if (nrd_reflections) {
        scheduler.DeferOperation([pass = std::move(nrd_reflections),
                                  hits = std::move(nrd_reflection_hits)] {});
    }
}

bool RtBounce::PrepareNrdReflections(vk::CommandBuffer cmd, vk::Extent2D cells,
                                      vk::Pipeline& trace, vk::Pipeline& final_pass) {
    if (nrd_reflections && nrd_reflections->Extent() != cells) {
        RetireNrdReflections();
    }
    if (!nrd_reflections) {
        nrd_reflections = std::make_unique<RtNrdPass>(
            instance.GetPhysicalDevice(), instance.GetDevice(), instance.GetAllocator(), cells,
            false, NrdSignal::Specular);
        // Binding 72 starts with the usual hit distances, followed by five floats per cell.
        const auto bytes = vk::DeviceSize(cells.width) * cells.height * 6 * sizeof(float);
        nrd_reflection_hits = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    }
    if (!nrd_reflection_hits) {
        nrd_problem = "Could not allocate the reflection guides.";
        return false;
    }
    // Both variants must be available before the trace uses the extended buffer.
    if (nrd_reflections->Prepare(cmd)) {
        const auto guided = nrd_reflections->Reflect(*reflect_pipeline_layout, false);
        const auto composite = nrd_reflections->Reflect(*reflect_final_pipeline_layout, true);
        if (guided && composite) {
            trace = guided;
            final_pass = composite;
            return true;
        }
    }
    nrd_problem = nrd_reflections->Error();
    return false;
}

bool RtBounce::ReserveNrdRestir(vk::DeviceSize bytes) {
    if (nrd_restir_bytes >= bytes) {
        return true;
    }
    if (nrd_restir_failed_bytes == bytes) {
        return false;
    }
    // NRD still uses the built-in history, so reuse requires its own buffers.
    std::array<std::unique_ptr<RtBuffer>, 2> history;
    for (auto& buffer : history) {
        buffer = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
        if (!buffer) {
            nrd_restir_failed_bytes = bytes;
            return false;
        }
    }
    for (auto& buffer : nrd_restir_history) {
        if (buffer) {
            scheduler.DeferOperation([old = std::move(buffer)] {});
        }
    }
    nrd_restir_history = std::move(history);
    nrd_restir_bytes = bytes;
    nrd_restir_failed_bytes = 0;
    restir_history_valid = false;
    return true;
}

void RtBounce::RetireNrd() {
    RetireNrdReflections();
    if (nrd_restir_bytes) {
        scheduler.DeferOperation([history = std::move(nrd_restir_history)] {});
        restir_history_valid = false;
    }
    nrd_restir_bytes = nrd_restir_failed_bytes = 0;
    // Keep the last gain until the next trace so leaving NRD resets the built-in filter.
    if (nrd_pass) {
        // Earlier submissions still reference the guide, images, pipeline and descriptor sets.
        scheduler.DeferOperation([pass = std::move(nrd_pass), guide = std::move(nrd_guide)] {});
    }
}
#endif

bool RtBounce::ConsumeRrLobeTransition() {
    const bool active = recorded && sampling_used == BbSettings::LightSampling::Probabilistic;
    bool changed = active != std::exchange(rr_lobe_active, active);
    const bool expanded = active && rr_expanded_recorded;
    const auto lobes = expanded ? lobe_sampling_recorded : LobeSampling{};
    const auto previous_lobes = std::exchange(lobe_sampling_active, lobes);
    if (lobes != previous_lobes) {
#ifndef BB_PT_PUBLIC
        std::printf("RT path: later lobes %s, weak path roulette %s, mixed-cell reuse %s, "
                    "sharp reflection priority %s\n",
                    lobes.later_lobes ? "on" : "off", lobes.roulette ? "on" : "off",
                    lobes.share_cell_ray ? "on" : "off", lobes.prioritize_sharp ? "on" : "off");
        if (lobes.direct_materials != previous_lobes.direct_materials) {
            std::printf("RT path: direct material evaluation %s\n",
                        lobes.direct_materials ? "on" : "off");
        }
        if (lobes.direct_reflect != previous_lobes.direct_reflect ||
            lobes.direct_sharp != previous_lobes.direct_sharp ||
            lobes.rough_estimate != previous_lobes.rough_estimate) {
            std::printf("RT path: regular reflection direct material evaluation %s, "
                        "sharp reflection direct material evaluation %s, rough estimate %s\n",
                        lobes.direct_reflect ? "on" : "off", lobes.direct_sharp ? "on" : "off",
                        lobes.rough_estimate ? "on" : "off");
        }
        if (lobes.leaf_direct != previous_lobes.leaf_direct) {
            std::printf("RT path: Probabilistic leaf direct lighting %s\n",
                        lobes.leaf_direct ? "on" : "off");
        }
#endif
        changed = true;
    }
    if (expanded != std::exchange(rr_expanded_active, expanded)) {
        std::printf("RT path: Probabilistic metals and wet ground %s\n",
                    expanded ? "on" : "off");
        changed = true;
    }
    if (changed && !recorded) {
        reflect_history_valid = reflect_final_history_valid = false;
    }
    return changed;
}

void RtBounce::OnFrameStart() {
    sampling_used = BbSettings::LightSampling::Standard;
    rr_expanded_recorded = false;
    lobe_sampling_recorded = {};
#ifndef BB_PT_PUBLIC
    reflection_pipeline_used = 0;
    main_pipeline_used = 0;
#ifdef BB_SHARC
    sharc.active = false;
    sharc.problem = nullptr;
    const auto& lighting = BbSettings::Get();
    const bool enabled = lighting.rt_debug_sharc && lighting.rt_path && lighting.rt_shadows &&
                         lighting.rt_path_denoiser == 1 &&
                         lighting.rt_light_sampling == BbSettings::LightSampling::Standard;
    if ((!enabled || lighting.rt_debug_sharc_shared) && sharc.storage) {
        // Release only after all queued queries have finished. Keep the pipelines for toggling.
        scheduler.DeferOperation([storage = std::move(sharc.storage)] {});
    }
    if (!enabled) {
        sharc.failed = sharc.shared_failed = false;
    }
#endif
#endif
#ifdef BB_NRD
    nrd_ran = false;
    nrd_reflections_ran = false;
    nrd_problem = nullptr;
    const auto& denoising = BbSettings::Get();
    if (nrd_pass && (!denoising.rt_path || !denoising.rt_shadows ||
                     denoising.rt_path_denoiser != 2)) {
        RetireNrd();
    } else if (nrd_reflections && (!denoising.rt_debug_nrd_reflections || !denoising.rt_reflect)) {
        RetireNrdReflections();
    }
#endif
    recorded = false;
    water_shoreline_copy = nullptr;
    water_shoreline_target = {};
    water_color_batch = {};
    scene_captured_this_frame = false;
    local_exposure_probe_uv = {-1.0f, -1.0f};
    if (local_exposure_probe_pending && scheduler.IsFree(local_exposure_probe_tick)) {
        const auto* values = static_cast<const float*>(local_exposure_readback->mapped);
        std::printf("RT exposure: probe output pixel (%u, %u) strength %.2f "
                    "global gain %.3f local gain %.3f contrast %.3f stops support %.3f\n",
                    local_exposure_probe_pixel[0], local_exposure_probe_pixel[1],
                    local_exposure_probe_strength, values[0], values[1], values[2], values[3]);
        local_exposure_probe_pending = false;
    }
    spec_hit_written = false;
    particle_ready = false;
    lights.clear();
    light_draws = 0;
    dropped = 0;
    if (frames_without_record > 0) {
        NoteNotTraced("no Record (the composite pass not seen, or no TLAS)");
    }
    ++frames_without_record; // Record zeroes it; many frames without one mean a load screen
    UpdateGameWind();
    NoteBursts();
}

void RtBounce::NoteBursts() {
    const auto now = std::chrono::steady_clock::now();
    const bool physics = FogPhysicsActive();
    // A frame counts as 0.1 s at most, so a load screen's wait does not age the bursts.
    const float seconds =
        std::min(std::chrono::duration<float>(now - sprite_bursts_frame).count(), 0.1f);
    sprite_bursts_frame = now;
    if (physics) {
        std::erase_if(fog_punches, [&](const FogPunch& punch) {
            return std::chrono::duration<float>(now - std::max(punch.grown, punch.streak_seen))
                       .count() > FogPunchKeep;
        });
        NoteStreaks(now);
        NoteGunfire(now);
        // The shown balls ease toward the grown ones.
        const float ease = 1.0f - std::exp(-seconds / FogPunchEase);
        for (FogPunch& punch : fog_punches) {
            if (punch.shown > 0.0f) {
                // Within 2% the ball has arrived. A ball still growing keeps its hole open.
                punch.shown += (punch.ball - punch.shown) * ease;
                if (punch.ball - punch.shown < 0.02f * punch.ball) {
                    punch.shown = punch.ball;
                }
                for (int c = 0; c < 3; ++c) {
                    punch.shown_at[c] += (punch.ball_at[c] - punch.shown_at[c]) * ease;
                }
            }
        }
    }
    // Update the sprite lights from the sprites just drawn.
    sprite_lights.EndFrame(sprite_camera, seconds);
    // The camera is the last Record's: the sprites just drawn were drawn from there.
    const bool punching = physics && RtTuning::FogFlowBursts > 0.0f;
    for (const RtSpriteBursts::Punch& burst : sprite_bursts.EndFrame(late.eye, seconds)) {
        if (!punching) {
            continue;
        }
        // The punch this burst belongs to: the latest it joined (not for a wave, which is a new
        // hit), else the nearest young one its ball touches, else a new one of its own.
        const auto holds = [&](const FogPunch& punch) {
            return punch.burst_id == burst.burst ||
                   std::ranges::find(punch.joined, burst.burst) != punch.joined.end();
        };
        auto into = fog_punches.end();
        if (!burst.wave) {
            const auto latest = std::find_if(fog_punches.rbegin(), fog_punches.rend(), holds);
            if (latest != fog_punches.rend()) {
                into = std::prev(latest.base());
            }
        }
        if (into == fog_punches.end()) {
            float nearest = 1e9f;
            for (auto it = fog_punches.begin(); it != fog_punches.end(); ++it) {
                // A flash's punch takes bursts only while gunshots can punch the fog.
                if ((!it->burst && RtTuning::FogFlowShots <= 0.0f) || it->gunfire ||
                    it->projectile ||
                    std::chrono::duration<float>(now - it->born).count() > FogPunchJoinFor) {
                    continue;
                }
                const float d = Apart(it->ball_at, burst.at);
                if (d <= it->ball + burst.radius && d < nearest) {
                    nearest = d;
                    into = it;
                }
            }
        }
        const char* what = burst.wave    ? "a new wave in it, it punches again"
                           : burst.first ? "it punches the fog"
                                         : "grown, it punches again";
        u32 joined_to = 0;
        // An index, not an iterator: pushing a new punch may reallocate the list.
        size_t index = size_t(into - fog_punches.begin());
        if (into != fog_punches.end()) {
            // The ball grows to the smallest ball round both, up to RtSpriteBursts::Widest.
            FogPunch& punch = *into;
            const float d = Apart(punch.ball_at, burst.at);
            float radius = punch.ball;
            std::array<float, 3> centre = punch.ball_at;
            if (d + punch.ball <= burst.radius) {
                radius = burst.radius;
                centre = burst.at;
            } else if (d + burst.radius > punch.ball) {
                radius = 0.5f * (d + punch.ball + burst.radius);
                const float t = (radius - punch.ball) / std::max(d, 1e-6f);
                for (int c = 0; c < 3; ++c) {
                    centre[c] += (burst.at[c] - centre[c]) * t;
                }
            }
            radius = std::min(radius, RtSpriteBursts::Widest);
            if (radius > 1.01f * punch.ball) {
                punch.grown = now;
            }
            punch.ball = std::max(punch.ball, radius);
            punch.ball_at = centre;
            if (!holds(punch)) {
                punch.joined.push_back(burst.burst);
                ++fog_punch_joined;
                what = burst.wave ? "a new wave in it, it joins a young punch"
                                  : "it joins a young punch";
            } else {
                what = "grown, its punch grows";
            }
            joined_to = punch.burst ? punch.burst_id : punch.lamp_id;
        } else {
            // A new punch at full strength with a ball as wide as the burst. Like a blast, it
            // throws the air above it upward (unless impacts push the fog sideways).
            FogPunch punch;
            punch.at = punch.to = punch.ball_at = burst.at;
            punch.ball = burst.radius;
            punch.strength_used = FogPunchFull;
            punch.push = {0.0f, BlastLift, 0.0f};
            punch.born = punch.grown = now;
            punch.record = records;
            punch.burst = true;
            punch.burst_id = burst.burst;
            index = fog_punches.size();
            fog_punches.push_back(punch);
            ++fog_punch_bursts;
        }
        if (fog_burst_lines < 300) {
            ++fog_burst_lines;
            const FogPunch& punch = fog_punches[index];
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: burst %u of texture %016llx at (%.2f %.2f %.2f), %.1f m from "
                            "the camera, %.2f s old: %u sprites spread %.2f m, the largest %.2f m, "
                            "radius %.2f m: %s%s, a ball of %.2f m\n",
                            burst.burst, static_cast<unsigned long long>(burst.texture.key),
                            burst.at[0], burst.at[1], burst.at[2],
                            std::hypot(burst.at[0] - late.eye[0], burst.at[1] - late.eye[1],
                                       burst.at[2] - late.eye[2]),
                            burst.age, burst.sprites, burst.spread, burst.size, burst.radius, what,
                            joined_to ? fmt::format(" ({} {}'s)", punch.burst ? "burst" : "lamp id",
                                                    joined_to)
                                            .c_str()
                                      : "",
                            punch.ball);
            }
        }
    }
    // The bursts that came and went, for the menu's list (a texture can be marked from it).
    auto& settings = BbSettings::Get();
    const std::span lately = sprite_bursts.Lately();
    static_assert(RtSpriteBursts::LatelyMost == BbSettings::SpriteBurstsListed);
    for (size_t i = 0; i < lately.size(); ++i) {
        const RtSpriteBursts::Seen& seen = lately[i];
        settings.rt_sprite_lately_key[i] = seen.texture.key;
        settings.rt_sprite_lately_dims[i] =
            int(std::min<u32>(seen.texture.width, 0xFFFF) << 16 |
                std::min<u32>(seen.texture.height, 0xFFFF));
        settings.rt_sprite_lately_sprites[i] = int(seen.sprites);
        settings.rt_sprite_lately_radius[i] = seen.radius;
        settings.rt_sprite_lately_lasted[i] = seen.lasted;
        settings.rt_sprite_lately_away[i] = seen.distance;
        settings.rt_sprite_lately_ago[i] = std::chrono::duration<float>(now - seen.ended).count();
    }
    settings.rt_sprite_lately_count = int(lately.size());
}

void RtBounce::NoteGunfire(std::chrono::steady_clock::time_point now) {
    const auto since = [&](auto from) { return std::chrono::duration<float>(now - from).count(); };
    // This frame's spark spawns grouped by spot, with the number of draws at each.
    std::vector<std::pair<std::array<float, 3>, u32>> spots;
    for (const SparkDraw& sparks : sparks_drawn) {
        if (!sparks.spawn) {
            continue;
        }
        const auto same = std::ranges::find_if(
            spots, [&](const auto& spot) { return Apart(spot.first, sparks.at) < 0.05f; });
        if (same != spots.end()) {
            ++same->second;
        } else {
            spots.push_back({sparks.at, 1});
        }
    }
    // Sparks flying from a young shot's muzzle give the shot's direction.
    for (GunShot& shot : gun_shots) {
        for (const SparkDraw& sparks : sparks_drawn) {
            if (!sparks.spawn && Apart(sparks.at, shot.muzzle) < GunMuzzleNear) {
                for (int c = 0; c < 3; ++c) {
                    shot.way[c] += sparks.velocity[c];
                }
            }
        }
    }
    sparks_drawn.clear();
    std::erase_if(gun_muzzles, [&](const GunMuzzle& m) { return since(m.last) > GunRepeatFor; });
    for (const auto& [at, draws] : spots) {
        // Two draws at one spot are a muzzle's spawn. Another where one was a moment ago means
        // a gun is firing; its shots from there that have not ended count as well.
        if (draws >= 2) {
            const auto muzzle = std::ranges::find_if(gun_muzzles, [&](const GunMuzzle& m) {
                return Apart(m.at, at) < GunMuzzleNear;
            });
            const bool firing = muzzle != gun_muzzles.end();
            if (firing) {
                muzzle->at = at;
                muzzle->last = now;
                ++muzzle->spawns;
                for (GunShot& shot : gun_shots) {
                    shot.counted |= Apart(shot.muzzle, at) < GunMuzzleNear;
                }
            } else {
                gun_muzzles.push_back({at, now, 1});
            }
            gun_shots.push_back({at, {}, now, firing});
            continue;
        }
        // A single draw is a hit. It belongs to the oldest young shot far enough from it.
        const auto shot = std::ranges::find_if(gun_shots, [&](const GunShot& s) {
            const float d = Apart(s.muzzle, at);
            return since(s.at) <= GunHitFor && d >= GunHitNearest && d <= GunHitFarthest;
        });
        if (shot != gun_shots.end()) {
            GunShotEnded(*shot, at, true, now);
            gun_shots.erase(shot);
        }
    }
    // Shots that hit nothing end GunMissLength away, in the direction their sparks flew.
    std::erase_if(gun_shots, [&](const GunShot& shot) {
        if (since(shot.at) <= GunHitFor) {
            return false;
        }
        const float length = std::hypot(shot.way[0], shot.way[1], shot.way[2]);
        if (length > 1e-6f) {
            std::array<float, 3> end;
            for (int c = 0; c < 3; ++c) {
                end[c] = shot.muzzle[c] + shot.way[c] / length * GunMissLength;
            }
            GunShotEnded(shot, end, false, now);
        } else if (shot.counted) {
            ++fog_gun_unaimed;
        }
        return true;
    });
}

void RtBounce::GunShotEnded(const GunShot& shot, const std::array<float, 3>& end, bool hit,
                            std::chrono::steady_clock::time_point now) {
    if (!shot.counted) {
        return;
    }
    // Its gun's channel, if the gun fired a moment ago from about there; else a new one.
    auto fire = std::ranges::find_if(fog_punches, [&](const FogPunch& punch) {
        return punch.gunfire && Apart(punch.at, shot.muzzle) < 2.0f * GunMuzzleNear &&
               std::chrono::duration<float>(now - punch.paired_at).count() <= GunIdle;
    });
    if (fire == fog_punches.end()) {
        FogPunch punch;
        punch.gunfire = punch.paired = true;
        punch.strength = punch.strength_used = GunStrength;
        punch.born = now;
        punch.record = records;
        fog_punches.push_back(punch);
        fire = std::prev(fog_punches.end());
        if (fog_punch_lines < 300) {
            ++fog_punch_lines;
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: a gun firing at (%.2f %.2f %.2f): its shots make one channel\n",
                            shot.muzzle[0], shot.muzzle[1], shot.muzzle[2]);
            }
        }
    }
    fire->at = shot.muzzle;
    fire->to = end;
    fire->paired_at = fire->grown = now;
    ++fire->gun_shots;
    fire->gun_hits += hit;
    ++fog_gun_shots;
    fog_gun_hits += hit;
    if (fog_punch_lines < 300) {
        ++fog_punch_lines;
        if (BbPtLog::Detailed()) {
            std::printf("RT fog: gun shot %u: from (%.2f %.2f %.2f) %.1f m to (%.2f %.2f %.2f), %s\n",
                        fire->gun_shots, shot.muzzle[0], shot.muzzle[1], shot.muzzle[2],
                        Apart(shot.muzzle, end), end[0], end[1], end[2],
                        hit ? "its hit's sparks" : "no hit: the way its sparks flew");
        }
    }
}

void RtBounce::NoteStreaks(std::chrono::steady_clock::time_point now) {
    const auto since = [&](auto from) { return std::chrono::duration<float>(now - from).count(); };
    std::vector<FogPunch*> moved;
    for (const auto& [tail, head] : streaks_drawn) {
        // The streak this draw continues is the one whose head and tail are near its own. That
        // also matches a pellet flying beside it and the same streak drawn again.
        FogPunch* into = nullptr;
        float nearest = StreakStep;
        for (FogPunch& punch : fog_punches) {
            if (!punch.streak || punch.streak_ended ||
                Apart(punch.streak_tail, tail) > StreakStep) {
                continue;
            }
            const float d = Apart(punch.streak_head, head);
            if (d < nearest) {
                nearest = d;
                into = &punch;
            }
        }
        // Otherwise it is a new streak, given to the nearest young muzzle flash without one.
        if (!into) {
            nearest = StreakFromFlash;
            for (FogPunch& punch : fog_punches) {
                if (punch.streak || punch.burst || punch.hit || punch.blast || punch.gunfire ||
                    punch.projectile ||
                    since(punch.born) > StreakFlashFor) {
                    continue;
                }
                const float d = Apart(punch.at, tail);
                if (d < nearest) {
                    nearest = d;
                    into = &punch;
                }
            }
            if (!into) {
                ++fog_punch_streaks_alone;
                continue;
            }
            into->streak = true;
            into->streak_head = into->streak_sent = into->at;
            ++fog_punch_streaks;
        }
        // A bullet never flies back: the head only moves away from the muzzle.
        if (Apart(into->at, head) > Apart(into->at, into->streak_head)) {
            into->streak_head = head;
        }
        into->streak_tail = tail;
        into->streak_seen = now;
        if (std::ranges::find(moved, into) == moved.end()) {
            ++into->streak_frames;
            moved.push_back(into);
        }
    }
    streaks_drawn.clear();
    for (FogPunch& punch : fog_punches) {
        if (!punch.streak || punch.streak_ended || since(punch.streak_seen) <= StreakGone) {
            continue;
        }
        punch.streak_ended = true;
        if (fog_punch_lines < 300) {
            ++fog_punch_lines;
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: streak of lamp id %u's flash: flew %.1f m over %u frames to "
                            "(%.2f %.2f %.2f), %s\n",
                            punch.lamp_id, Apart(punch.at, punch.streak_head), punch.streak_frames,
                            punch.streak_head[0], punch.streak_head[1], punch.streak_head[2],
                            punch.paired ? fmt::format("its hit's flash {:.1f} m from its end",
                                                       Apart(punch.to, punch.streak_head))
                                               .c_str()
                                         : "no hit's flash");
            }
        }
    }
}

void RtBounce::UpdateGameWind() {
    const auto now = std::chrono::steady_clock::now();
    game_wind.EndFrame(std::chrono::duration<float>(now - game_wind_frame).count());
    game_wind_frame = now;
    const RtGameWind::Vec3& wind = game_wind.Velocity();
    auto& settings = BbSettings::Get();
    settings.rt_game_wind_x = wind[0];
    settings.rt_game_wind_z = wind[2];
    settings.rt_game_wind_trust = game_wind.Confidence();
    settings.rt_game_wind_sprites = int(game_wind.Followed());
    constexpr u32 LogEvery = 300; // frames
    if (frame_index % LogEvery == 0 && game_wind.Confidence() > 0.0f) {
        if (BbPtLog::Detailed()) {
            std::printf("RT fog: the game's wind %.2f m/s (x %.2f, z %.2f; its sprites rise %.2f), "
                        "trusted %.0f%%%s, %u sprites followed this frame; the fog has drifted "
                        "(%.1f %.1f) m with it, %.1f m on its own\n",
                        std::hypot(wind[0], wind[2]), wind[0], wind[2], wind[1],
                        game_wind.Confidence() * 100.0f,
                        fog_wind_known ? " (kept: measured in this area)" : "",
                        game_wind.Followed(), fog_drift[0], fog_drift[2], fog_drift[3]);
        }
    }
}

void RtBounce::AdvanceFogDrift(const Options::Fog& fog, float time) {
    constexpr float LongestStep = 0.1f; // s; the fog does not drift across a pause or a load
    const float seconds = std::clamp(time - fog_drift_time, 0.0f, LongestStep);
    fog_drift_time = time;
    const float follow = std::clamp(fog.wind_follow, 0.0f, 20.0f);
    // Once measured in this area, the wind stays as last measured (RtGameWind holds it) while
    // no sprite is in view. Handing over to Fog wind instead would send the wisps off in
    // another direction, at Fog wind's speed, each time the camera turns from the sprites.
    if (fog.area != fog_wind_area) {
        fog_wind_area = fog.area;
        fog_wind_known = false;
    }
    fog_wind_known = fog_wind_known || game_wind.Confidence() >= 1.0f;
    const float game_share =
        follow <= 0.0f ? 0.0f : fog_wind_known ? 1.0f : game_wind.Confidence();
    const RtGameWind::Vec3& wind = game_wind.Velocity();
    fog_drift_wind = {wind[0] * follow * game_share, wind[2] * follow * game_share};
    const float own = std::max(fog.wind, 0.0f) * (1.0f - game_share);
    if (fog.wisp_style == Options::Fog::WispCurled) {
        // One wind (DriftOf in rt_bounce.comp): Fog wind's share blows along a fixed heading,
        // in the same drift as the game's wind and in the wind the air grid carries.
        constexpr float HeadingX = 0.857493f, HeadingZ = 0.514496f; // (1, 0.6) normalised
        fog_drift_wind[0] += own * HeadingX;
        fog_drift_wind[1] += own * HeadingZ;
    } else {
        fog_drift[3] += own * seconds;
    }
    fog_drift[0] += fog_drift_wind[0] * seconds;
    fog_drift[2] += fog_drift_wind[1] * seconds;
}

u32 RtBounce::ParticleLightMode(const SpriteTexture& texture, bool covers) {
    using Shader::ParticleLight;
    using Kind = RtSpriteMarks::Kind;
    if (!particle_ready || texture.key == 0) {
        return 0;
    }
    // An additive overlay only contributes to the picker. It never feeds fog or lights.
    if (texture.overlay) {
        return particle_probing ? WithTextureSlot(texture, ParticleLight::ModeProbe, false) : 0;
    }
    // The texture's mark decides what the sprite is. An unmarked one is lit when it covers what
    // is behind it, and otherwise stays the game's: mode 0, and the epilogue is skipped. A
    // texture with light source marks shines by itself and is never lit.
    const Kind kind = sprite_marks.KindOf(texture.key);
    const u32 unmarked =
        (light_sprites && covers && !sprite_marks.LightTexture(texture.key)
             ? ParticleLight::ModeRelit
             : 0u) |
        // Watched while the menu's probe is armed, so the menu can list the texture.
        (particle_probing ? ParticleLight::ModeProbe : 0u);
    u32 mode = 0;
    switch (kind) {
    case Kind::Mist: {
        // Keep the marked sprite visible and lit when it does not feed the fog.
        if (!fog_options.reactive_mist) {
            mode = ParticleLight::ModeRelit;
            break;
        }
        // The fog stands in for the sprite. Its splats feed the presence volume only when a fog
        // source reads it. The sprite is hidden while the fog runs, whatever the fog's source.
        const bool hide = fog_options.on && fog_options.hide_sprites && fog_ran_last_frame;
        mode = ParticleLight::ModeMist | (fog_sprites_splat ? ParticleLight::ModeSplat : 0u) |
               (hide && !particle_debug ? ParticleLight::ModeInvisible : 0u);
        break;
    }
    case Kind::Relit:
        // Drawn in its own shape, multiplied by the light around it. With a "Relit smoke fog
        // amount" it leaves fog of its own as well.
        mode = ParticleLight::ModeRelit | (fog_relit_splat ? ParticleLight::ModeSplat : 0u);
        break;
    case Kind::Hint: {
        if (!fog_options.reactive_mist) {
            mode = ParticleLight::ModeRelit | (unmarked & ParticleLight::ModeProbe);
            break;
        }
        // Its position is read on the CPU (NoteHintSprites). It is hidden while its mist runs
        // (Options::Fog::level_hide) and otherwise drawn as an unmarked sprite.
        const bool hide = fog_options.on && fog_options.level_hide && fog_ran_last_frame &&
                          fog_options.level_density > 0.0f && fog_options.area != 0;
        mode = unmarked | (hide && !particle_debug ? ParticleLight::ModeInvisible : 0u);
        break;
    }
    case Kind::Lit:
        // The light alone: no fog of its own.
        mode = ParticleLight::ModeRelit;
        break;
    case Kind::Kept:
        mode = unmarked & ParticleLight::ModeProbe;
        break;
    case Kind::None:
        mode = unmarked;
        break;
    }
    if (particle_debug) {
        mode |= ParticleLight::ModeDebug;
    }
    if (mode == 0) {
        return 0;
    }
    return WithTextureSlot(texture, mode, kind == Kind::Mist);
}

u32 RtBounce::IndirectParticleMode(const SpriteTexture& texture) {
    using Shader::ParticleLight;
    if (!ParticleLightReady() || !texture.key) {
        return 0;
    }
    // Use the same marks, but keep the draw alive when hidden so the probe and fog
    // still see its fragments. There is no ordered sprite list for tracking wind.
    SpriteTexture sprite = texture;
    sprite.indirect = true;
    u32 mode = ParticleLightMode(sprite, false);
    if (TextureHidden(sprite.key)) {
        mode |= ParticleLight::ModeHideOutput;
    }
    if (HintSprite(sprite) && fog_options.reactive_mist && fog_options.on && fog_options.area) {
        if (hint_readback) {
            hint_cells_written = true;
            mode |= ParticleLight::ModeHintCells;
        } else {
            mode &= ~ParticleLight::ModeInvisible;
        }
    }
    return mode;
}

void RtBounce::UpdateIndirectHints(vk::CommandBuffer cmdbuf, const Options& options) {
    // The transfer may finish several frames later. Never wait for it or apply a result
    // after an area change or the removal of a hint mark.
    if (hint_read_pending && scheduler.IsFree(hint_read_tick)) {
        hint_read_pending = false;
        if (hint_read_area && hint_read_area == options.fog.area && hint_read_area == fog_options.area &&
            hint_read_generation == options.cache_generation) {
            const auto* words = static_cast<const u32*>(hint_readback->mapped);
            std::array<RtMistLevels::Point, 256> points;
            size_t count = 0;
            for (u32 w = 0; w < VolumeCount / 32 && count < points.size(); ++w) {
                for (u32 bits = words[w]; bits && count < points.size(); bits &= bits - 1) {
                    const u32 cell = w * 32 + u32(std::countr_zero(bits));
                    points[count++] = RtCircularParticles::CellCentre(cell, hint_read_window);
                }
            }
            if (count) {
                NoteHintSprites(std::span(points.data(), count));
            }
        }
    }
    if (!std::exchange(hint_cells_written, false)) {
        return;
    }
    // Copy the previous draw's compact occupancy mask. Clear it even if the last
    // transfer is still in flight so the next window never inherits stale locations.
    const auto barrier = [&](vk::PipelineStageFlags2 src, vk::AccessFlags2 reads,
                             vk::PipelineStageFlags2 dst, vk::AccessFlags2 writes) {
        const vk::MemoryBarrier2 sync{.srcStageMask = src, .srcAccessMask = reads,
                                      .dstStageMask = dst, .dstAccessMask = writes};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &sync});
    };
    using Stage = vk::PipelineStageFlagBits2;
    using Access = vk::AccessFlagBits2;
    barrier(Stage::eFragmentShader, Access::eShaderWrite, Stage::eTransfer,
            Access::eTransferRead | Access::eTransferWrite);
    if (!hint_read_pending && fog_options.area == options.fog.area &&
        particle_generation == options.cache_generation && particle_previous_valid) {
        cmdbuf.copyBuffer(particle_grid->buffer, hint_readback->buffer,
                          vk::BufferCopy{HintCellsOffset, 0, HintCellsBytes});
        barrier(Stage::eTransfer, Access::eTransferRead | Access::eTransferWrite,
                Stage::eHost | Stage::eTransfer, Access::eHostRead | Access::eTransferWrite);
        hint_read_tick = scheduler.CurrentTick();
        hint_read_pending = true;
        hint_read_area = fog_options.area;
        hint_read_generation = particle_generation;
        hint_read_window = particle_previous;
    }
    if (particle_cleared && particle_generation == options.cache_generation) {
        cmdbuf.fillBuffer(particle_grid->buffer, HintCellsOffset, HintCellsBytes, 0u);
    }
}

u32 RtBounce::WithTextureSlot(const SpriteTexture& texture, u32 mode, bool mist) {
    using Shader::ParticleLight;
    // The texture's slot, by which the probe and the debug colours refer to it: a mist
    // mark's index, or the texture's index in sprite_slots after the mist slots.
    static_assert(RtSpriteMarks::Most == ParticleLight::MistSlots);
    u32 slot = ParticleLight::SlotMask;
    if (mist) {
        slot = u32(sprite_marks.MistSlot(texture.key));
        if (slot < indirect_mist_keys.size()) {
            indirect_mist_keys[slot] = texture.indirect ? texture.key : 0;
        }
    } else {
        size_t index = size_t(std::ranges::find(sprite_slots, texture.key, &SpriteTexture::key) -
                              sprite_slots.begin());
        if (index == sprite_slots.size()) {
            if (ParticleLight::MistSlots + sprite_slots.size() < ParticleLight::SlotMask) {
                sprite_slots.push_back(texture);
                sprite_slot_frames.push_back(frame_index);
            } else {
                // Full: reuse the slot unused longest, if it has been idle long enough.
                index = size_t(std::ranges::min_element(sprite_slot_frames) -
                               sprite_slot_frames.begin());
                if (frame_index - sprite_slot_frames[index] >= SpriteSlotIdle) {
                    sprite_slots[index] = texture;
                } else {
                    index = sprite_slots.size();
                }
            }
        }
        if (index < sprite_slots.size()) {
            sprite_slot_frames[index] = frame_index;
            slot = ParticleLight::MistSlots + u32(index);
        }
    }
    return mode | slot << ParticleLight::SlotShift;
}

void RtBounce::NoteNotTraced(const char* reason) {
    // Logs every change between tracing and not tracing, with the reason, up to a cap. The
    // one-shot warnings elsewhere report only the first time.
    if (reason == not_traced_reason || not_traced_logged >= 4000) {
        return;
    }
    ++not_traced_logged;
    if (reason) {
        std::printf("RT path: frame %u not traced: %s\n", frame_index, reason);
    } else {
        std::printf("RT path: frame %u traced again (%u frames off: %s)\n", frame_index,
                    frame_index - not_traced_since, not_traced_reason);
    }
    if (!not_traced_reason) {
        not_traced_since = frame_index;
    }
    not_traced_reason = reason;
}

void RtBounce::NoteLights(const float* records, u32 count, bool family_b) {
    ++light_draws;
    for (u32 i = 0; i < count; ++i) {
        Light light;
        light.family_b = family_b;
        light.draws_a = family_b ? 0 : 1;
        light.draws_b = family_b ? 1 : 0;
        const float* r = records + 16 * i;
        // View position, k, diffuse colour, specular exponent scale, specular colour (floats
        // 0-10 of the record).
        std::memcpy(light.record.data(), r, sizeof(light.record));
        // Lamps are matched by position and k only. A flickering lamp reaches different draws
        // of one frame with different colours; the first one counts. A lamp drawn by both
        // shader families keeps family B for its brighter specular window, since which family
        // shades a given pixel's tile cannot be known per pixel.
        const auto seen = std::ranges::find_if(lights, [&](const Light& l) {
            return std::memcmp(l.record.data(), light.record.data(), 4 * sizeof(float)) == 0;
        });
        if (seen != lights.end()) {
            seen->family_b |= light.family_b;
            seen->draws_a += light.draws_a;
            seen->draws_b += light.draws_b;
            continue;
        }
        // More than the trace's MaxLights are kept and Record picks among them by reach. The
        // first by draw order would miss lamps a few metres away when a wide vista is in view.
        if (lights.size() >= MaxFrameLights) {
            ++dropped;
            continue;
        }
        lights.push_back(light);
    }
}

// The game often repeats a carried lamp's position for a frame and catches up with a double
// step on the next (most often every 4th frame) while the player keeps moving. A lamp that
// stops for a frame makes the shadows of nearby casters jump, because a caster close to the
// light magnifies its movement many times on a distant wall. So on the first frame of a repeat
// the lamp carries on by its last step. See docs/RT_SHADOWS.md, "Hip lantern shadow shake".
std::array<float, 4> RtBounce::LampPosition(KnownLamp& lamp, const std::array<float, 4>& drawn_at,
                                            bool drawn_last_frame) {
    constexpr float RepeatTolerance = 0.0005f; // m; the view transform's rounding
    constexpr float LargestWalkStep = 0.25f;   // m a frame; more is a hop (a bullet, a warp)

    const std::array<float, 3> moved{drawn_at[0] - lamp.game_position[0],
                                     drawn_at[1] - lamp.game_position[1],
                                     drawn_at[2] - lamp.game_position[2]};
    const float moved_length = std::hypot(moved[0], moved[1], moved[2]);
    const bool repeated = drawn_last_frame && moved_length < RepeatTolerance;

    std::array<float, 4> position = drawn_at;
    if (repeated) {
        if (RtTuning::LampFillRepeats && lamp.moving && lamp.game_position_repeats == 0) {
            for (int axis = 0; axis < 3; ++axis) {
                position[axis] += lamp.game_step[axis];
            }
        }
        ++lamp.game_position_repeats;
    } else {
        // This move covers the frames the position stood still as well.
        const float frames = float(lamp.game_position_repeats + 1);
        const bool walking = drawn_last_frame && moved_length / frames < LargestWalkStep;
        for (int axis = 0; axis < 3; ++axis) {
            lamp.game_step[axis] = walking ? moved[axis] / frames : 0.0f;
        }
        lamp.game_position_repeats = 0;
    }
    lamp.game_position = {drawn_at[0], drawn_at[1], drawn_at[2]};
    return position;
}

// BB_RT_LAMP_TRACE=<file>: one CSV line per frame for the carried lamp nearest the camera (M)
// and one for the nearest still lamp (S): the game's position, the traced one, the camera. A
// still lamp that shakes as the camera moves would mean the view does not fit the game's lights.
void RtBounce::TraceLampPositions(const std::array<float, 4>& camera) const {
    static std::FILE* const trace = [] {
        const char* const path = std::getenv("BB_RT_LAMP_TRACE");
        std::FILE* const file = path ? std::fopen(path, "w") : nullptr;
        if (file) {
            std::fputs("record,kind,id,game_x,game_y,game_z,used_x,used_y,used_z,"
                       "cam_x,cam_y,cam_z\n",
                       file);
        }
        return file;
    }();
    if (!trace) {
        return;
    }
    const auto nearest_drawn = [&](bool moving) {
        const KnownLamp* nearest = nullptr;
        float nearest_distance = std::numeric_limits<float>::max();
        for (const KnownLamp& lamp : known_lamps) {
            if (lamp.mesh || lamp.moving != moving || lamp.last_seen != records) {
                continue;
            }
            const float distance = std::hypot(lamp.position_k[0] - camera[0],
                                              lamp.position_k[1] - camera[1],
                                              lamp.position_k[2] - camera[2]);
            if (distance < nearest_distance) {
                nearest = &lamp;
                nearest_distance = distance;
            }
        }
        return nearest;
    };
    for (const KnownLamp* lamp : {nearest_drawn(true), nearest_drawn(false)}) {
        if (lamp) {
            std::fprintf(trace, "%llu,%c,%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                         (unsigned long long)records, lamp->moving ? 'M' : 'S', lamp->id,
                         lamp->game_position[0], lamp->game_position[1], lamp->game_position[2],
                         lamp->position_k[0], lamp->position_k[1], lamp->position_k[2], camera[0],
                         camera[1], camera[2]);
        }
    }
    std::fflush(trace);
}

std::vector<std::array<float, 8>> RtBounce::FrameLamps(const CameraMotion::View& view,
                                                       bool remove_player_light) const {
    std::vector<std::array<float, 8>> out;
    const auto& m = view.inv_view;
    for (const Light& light : lights) {
        const auto& r = light.record;
        const auto& player = PlayerLight;
        const bool is_player =
            std::abs(r[4] - player[0]) < 1e-4f && std::abs(r[5] - player[1]) < 1e-4f &&
            std::abs(r[6] - player[2]) < 1e-4f && std::abs(r[3] - player[3]) < 1e-4f;
        if ((is_player && remove_player_light) || std::max({r[4], r[5], r[6]}) <= 0.0f ||
            r[3] <= 0.0f) {
            continue;
        }
        std::array<float, 8> lamp{};
        for (int row = 0; row < 3; ++row) {
            lamp[row] = m[row * 4] * r[0] + m[row * 4 + 1] * r[1] + m[row * 4 + 2] * r[2] +
                        m[row * 4 + 3];
        }
        lamp[3] = r[3];
        lamp[4] = r[4];
        lamp[5] = r[5];
        lamp[6] = r[6];
        out.push_back(lamp);
    }
    return out;
}

RtBounce::SpriteTexture RtBounce::SpriteTextureOfSlot(u32 slot) const {
    using Shader::ParticleLight;
    if (slot < ParticleLight::MistSlots) {
        if (slot >= sprite_marks.Mists().size()) {
            return {};
        }
        const auto& mark = sprite_marks.Mists()[slot];
        return {mark.key, mark.width, mark.height, false, indirect_mist_keys[slot] == mark.key};
    }
    const u32 other = slot - ParticleLight::MistSlots;
    return other < sprite_slots.size() ? sprite_slots[other] : SpriteTexture{};
}

void RtBounce::PublishProbedSprites(u32* stats_words, const SpriteTexture& last_drawn) {
    using Shader::ParticleLight;
    auto& settings = BbSettings::Get();
    // While the cursor is over the menu no row is dropped or replaced.
    const bool hold = settings.rt_sprite_probe_hold.load(std::memory_order_relaxed);
    const auto note = [&](const SpriteTexture& texture) {
        if (texture.key == 0) {
            return;
        }
        const auto known = std::ranges::find(probed_sprites, texture.key,
                                             [](const ProbedSprite& p) { return p.texture.key; });
        if (known != probed_sprites.end()) {
            known->seen = records;
        } else if (probed_sprites.size() < size_t(BbSettings::ProbedSpritesMost)) {
            probed_sprites.push_back({texture, records});
        } else if (!hold) {
            // Full: replace the row seen longest ago, in place.
            const auto oldest = std::ranges::min_element(probed_sprites, {}, &ProbedSprite::seen);
            if (oldest->seen != records) {
                *oldest = {texture, records};
            }
        }
    };
    // Read and clear the slot set. A bit the shader sets in between shows up a frame later.
    for (u32 word = 0; word < ParticleLight::ProbeSlotWords; ++word) {
        u32 bits = std::exchange(stats_words[ParticleLight::ProbeSlotsWord + word], 0u);
        for (; bits != 0; bits &= bits - 1) {
            note(SpriteTextureOfSlot(word * 32 + u32(std::countr_zero(bits))));
        }
    }
    note(last_drawn);
    if (hold) {
        for (ProbedSprite& p : probed_sprites) {
            p.seen = records;
        }
    } else {
        std::erase_if(probed_sprites, [&](const ProbedSprite& p) {
            return records - p.seen > ProbedSpriteHold;
        });
    }
    // Rows keep their order; the menu is told which texture was drawn last.
    const size_t count = std::min<size_t>(probed_sprites.size(), BbSettings::ProbedSpritesMost);
    int front = -1;
    for (size_t i = 0; i < count; ++i) {
        const SpriteTexture& texture = probed_sprites[i].texture;
        settings.rt_sprite_probe_key[i] = texture.key;
        settings.rt_sprite_probe_dims[i] = int(texture.width << 16 | texture.height);
        settings.rt_sprite_probe_hidden[i] = sprite_marks.Hidden(texture.key);
        settings.rt_sprite_probe_overlay[i] = texture.overlay;
        settings.rt_sprite_probe_indirect[i] = texture.indirect;
        const RtSpriteMarks::Kind kind = sprite_marks.KindOf(texture.key);
        settings.rt_sprite_probe_kind[i] =
            kind == RtSpriteMarks::Kind::None && sprite_marks.LightEverywhere(texture.key)
                ? int(BbSettings::SpriteLight)
                : int(kind);
        settings.rt_sprite_probe_places[i] = int(sprite_marks.LightPlaces(texture.key));
        if (last_drawn.key != 0 && texture.key == last_drawn.key) {
            front = int(i);
        }
    }
    settings.rt_sprite_probe_front = front;
    settings.rt_sprite_probe_count = int(count);
}

namespace {
/// Brightness scale for a fire of `size` under a mark tuned for `mark_size`: their
/// ratio to the power of SpriteLightGrow. Use full brightness if either size is unknown.
float SpriteLightGrow(float size, float mark_size) {
    constexpr float power = std::clamp(RtTuning::SpriteLightGrow, 0.0f, 2.0f);
    if (!(mark_size > 0.0f) || !(size > 0.0f) || power <= 0.0f) {
        return 1.0f;
    }
    return std::clamp(std::pow(size / mark_size, power), 0.02f, 50.0f);
}

/// Distance from a point to a box, 0 inside it.
float BoxDistance(const std::array<float, 3>& low, const std::array<float, 3>& high,
                  const float* p) {
    std::array<float, 3> off{};
    for (size_t axis = 0; axis < 3; ++axis) {
        off[axis] = std::max({low[axis] - p[axis], p[axis] - high[axis], 0.0f});
    }
    return std::hypot(off[0], off[1], off[2]);
}
} // namespace

float RtBounce::SpriteReplaces() noexcept {
    return RtTuning::SpriteLightReplace;
}

bool RtBounce::SpriteReplaces(const KnownLamp& lamp, const std::array<float, 3>& low,
                              const std::array<float, 3>& high, float away) noexcept {
    if (!lamp.swayed) {
        return away < SpriteReplaces();
    }
    const float extent = std::max({high[0] - low[0], high[1] - low[1], high[2] - low[2]});
    return extent <= HeldFlame && away < std::min(SpriteReplaces(), HeldReplace);
}

RtBounce::KnownLamp* RtBounce::SpriteLightsLamp(const std::array<float, 3>& low,
                                                const std::array<float, 3>& high, float* away) {
    KnownLamp* nearest = nullptr;
    float nearest_distance = std::numeric_limits<float>::max();
    float nearest_any = nearest_distance;
    for (KnownLamp& k : known_lamps) {
        // Only lit game lamps that have settled, not a passing flash.
        if (k.mesh || k.colour == std::array<float, 3>{} ||
            (k.drawn_records < EffectSettled && !PlacedLight(k))) {
            continue;
        }
        const float d = BoxDistance(low, high, k.position_k.data());
        nearest_any = std::min(nearest_any, d);
        if (d < nearest_distance && SpriteReplaces(k, low, high, d)) {
            nearest_distance = d;
            nearest = &k;
        }
    }
    if (away) {
        *away = nearest_any;
    }
    return nearest;
}

void RtBounce::MarkSpriteLight(const SpriteTexture& texture, bool place, u32 area,
                               const std::array<float, 3>& tint) {
    auto& settings = BbSettings::Get();
    const auto note = [&](int what) {
        settings.rt_sprite_light_note = what;
        ++settings.rt_sprite_light_note_serial;
    };
    RtSpriteMarks::Light mark;
    mark.key = texture.key;
    mark.width = texture.width;
    mark.height = texture.height;
    // Use the sprite's own hue when the probe read one.
    const float peak = std::max({tint[0], tint[1], tint[2]});
    const bool tinted = std::isfinite(tint[0]) && std::isfinite(tint[1]) &&
                        std::isfinite(tint[2]) && peak > 1e-3f &&
                        std::min({tint[0], tint[1], tint[2]}) >= 0.0f;
    if (tinted) {
        mark.colour = {tint[0] / peak, tint[1] / peak, tint[2] / peak};
    }
    const RtSpriteMarks::Light* const own = sprite_marks.LightEverywhere(texture.key);
    // If the fire under the cursor has a game lamp, start the mark from that lamp's colour,
    // brightness and reach, so marking the fire does not change how bright the place is.
    const std::optional<RtSpriteLights::Picked> source =
        sprite_lights.Pick(texture.key, sprite_camera, settings.probe_u, settings.probe_v);
    bool from_lamp = false;
    if (source) {
        mark.size = source->size;
    }
    const auto take_lamp = [&] {
        KnownLamp* const lamp =
            source ? SpriteLightsLamp(source->low, source->high, nullptr) : nullptr;
        if (!lamp) {
            return;
        }
        std::array<float, 3> colour = lamp->colour_avg;
        float reach = 1.0f / std::sqrt(std::max(lamp->position_k[3], 1e-6f));
        if (const RtLampMarks::Edit* const edit = LampEdit(*lamp)) {
            // Leave a live lamp multiplier out of the mark so it only applies once.
            const float intensity_scale = edit->MarkIntensityScale();
            for (size_t c = 0; c < 3; ++c) {
                colour[c] *= intensity_scale * edit->tint[c];
            }
            if (edit->reach > 0.0f) {
                reach = edit->reach;
            }
        }
        const float lamp_peak = std::max({colour[0], colour[1], colour[2]});
        if (!(lamp_peak > 1e-4f) || !std::isfinite(lamp_peak) || !std::isfinite(reach)) {
            return;
        }
        mark.colour = {colour[0] / lamp_peak, colour[1] / lamp_peak, colour[2] / lamp_peak};
        mark.intensity = std::clamp(lamp_peak / CandleBrightness, 0.05f,
                                    RtSpriteMarks::MaxIntensity);
        mark.reach = std::clamp(reach, 0.5f, RtSpriteMarks::MaxReach);
        from_lamp = true;
        std::printf("RT sprite lights: the mark starts as the game's lamp %u there shines: "
                    "colour %.2f %.2f %.2f, intensity %.2f (the lamp's %.2f), reach %.1f m\n",
                    lamp->id, mark.colour[0], mark.colour[1], mark.colour[2], mark.intensity,
                    lamp_peak / CandleBrightness, mark.reach);
    };
    if (!place) {
        if (own) {
            note(1); // already marked: keep its values
            return;
        }
        take_lamp();
    } else {
        if (area == 0) {
            std::printf("RT sprite lights: no place marked: the area is not known here\n");
            note(3);
            return;
        }
        if (!source) {
            std::printf("RT sprite lights: no place marked: no sprite of texture %016llx is "
                        "being drawn in front of the camera\n",
                        static_cast<unsigned long long>(texture.key));
            note(2);
            return;
        }
        if (const RtSpriteMarks::Light* const held =
                sprite_marks.LightFor(texture.key, area, source->at); held && held->place) {
            note(1); // already marked: keep its values
            return;
        }
        mark.place = true;
        mark.area = area;
        mark.at = source->at;
        mark.within = std::max(RtSpriteMarks::PlaceWithin, source->spread + 0.5f);
        // A place mark on a marked texture starts with the brightness that mark gives this
        // fire now, unless the fire has a game lamp to start from.
        if (own) {
            const float grow =
                source->fixed_candle ? 1.0f : SpriteLightGrow(source->size, own->size);
            mark.intensity = std::min(own->intensity * grow, RtSpriteMarks::MaxIntensity);
            mark.reach = std::min(own->reach * std::sqrt(grow), RtSpriteMarks::MaxReach);
            mark.colour = own->colour;
        }
        take_lamp();
        std::printf("RT sprite lights: the fire under the cursor: texture %016llx at (%.2f "
                    "%.2f %.2f), %u sprites, spread %.2f m\n",
                    static_cast<unsigned long long>(texture.key), source->at[0], source->at[1],
                    source->at[2], source->sprites, source->spread);
    }
    if (!tinted && !from_lamp && !(place && own)) {
        std::printf("RT sprite lights: the probe read no colour of texture %016llx (another "
                    "sprite was drawn over it there): the mark starts in the candle's colour\n",
                    static_cast<unsigned long long>(texture.key));
    }
    note(sprite_marks.MarkLight(mark) != 0 ? 1 : 4);
}

void RtBounce::UnmarkSpriteLightPlace(u64 key, u32 area) {
    auto& settings = BbSettings::Get();
    int what = 6;
    if (const std::optional<RtSpriteLights::Picked> source =
            sprite_lights.Pick(key, sprite_camera, settings.probe_u, settings.probe_v)) {
        if (const RtSpriteMarks::Light* const held = sprite_marks.LightFor(key, area, source->at);
            held && held->place) {
            sprite_marks.RemoveLight(held->id);
            what = 5;
        }
    }
    settings.rt_sprite_light_note = what;
    ++settings.rt_sprite_light_note_serial;
}

const RtPlacedLights::Light* RtBounce::PlacedLight(KnownLamp& lamp) {
    const std::array<float, 3> at{lamp.position_k[0], lamp.position_k[1], lamp.position_k[2]};
    const auto still_there = [&](int index) {
        float d2 = 0.0f;
        for (size_t c = 0; c < 3; ++c) {
            const float d = placed_lights.At(index).light.position[c] - at[c];
            d2 += d * d;
        }
        return d2 < 0.09f;
    };
    if (lamp.placed_version != placed_lights.Version() ||
        (lamp.placed >= 0 && !still_there(lamp.placed))) {
        lamp.placed_version = placed_lights.Version();
        lamp.placed = placed_lights.Near(at);
    }
    return lamp.placed >= 0 ? &placed_lights.At(lamp.placed) : nullptr;
}

namespace {
/// True when k = 1 / radius^2 fits the placed light's radius: the lamp is then the placed light
/// drawn (the game uses the radius from its file), not a carried light passing the same spot.
bool PlacedRadius(const RtPlacedLights::Light& placed, float k) {
    const float radius = 1.0f / std::sqrt(std::max(k, 1e-6f));
    return std::abs(radius - placed.light.radius) < 0.05f * placed.light.radius;
}
} // namespace

bool RtBounce::FillLightAt(const std::array<float, 3>& at, const RtLampMarks::Look& look,
                           float k) const {
    int edit = lamp_marks.Find(at);
    if (edit < 0) {
        edit = lamp_marks.FindAlike(look);
    }
    if (edit >= 0 && lamp_marks.At(edit).fill != RtLampMarks::Fill::Rule) {
        return lamp_marks.At(edit).fill == RtLampMarks::Fill::Yes;
    }
    const int placed = placed_lights.Near(at);
    return placed >= 0 && placed_lights.At(placed).fill &&
           PlacedRadius(placed_lights.At(placed), k);
}

bool RtBounce::FillLight(KnownLamp& lamp, const RtLampMarks::Edit* edit) {
    if (lamp.mesh || lamp.moving) {
        return false;
    }
    if (edit && edit->key != RtLampMarks::Key::Effect && edit->fill != RtLampMarks::Fill::Rule) {
        return edit->fill == RtLampMarks::Fill::Yes;
    }
    const RtPlacedLights::Light* placed = PlacedLight(lamp);
    return placed && placed->fill && PlacedRadius(*placed, lamp.position_k[3]);
}

RtLampMarks::Look RtBounce::LampLook(const KnownLamp& lamp) {
    RtLampMarks::Look look;
    look.hue = lamp.hue;
    look.brightness = lamp.peak;
    look.radius = 1.0f / std::sqrt(std::max(lamp.position_k[3], 1e-6f));
    look.family_b = lamp.family_b;
    return look;
}

void RtBounce::PumpItemSpots() {
    char maps[8][16];
    const u32 count = runtime_loaded_maps(maps, 8);
    std::vector<std::string> names;
    for (u32 m = 0; m < count; ++m) {
        names.emplace_back(maps[m], strnlen(maps[m], sizeof(maps[m])));
    }
    std::ranges::sort(names);
    if (names == item_maps) {
        return;
    }
    item_maps = names;
    std::vector<RtGameLights::Spot> spots;
    for (const std::string& map : names) {
        std::vector<u8> msb;
        std::vector<std::array<float, 3>> items;
        unsigned area = 0, block = 0;
        if (std::sscanf(map.c_str(), "m%2u_%2u", &area, &block) != 2 ||
            !RtMovableObjects::ReadGameFile("/app0/dvdroot_ps4/map/mapstudio/" + map + ".msb.dcx",
                                            msb) ||
            !RtMapFiles::ParseMsbTreasures(msb, items)) {
            continue;
        }
        for (const auto& item : items) {
            spots.push_back({area * 100 + block, item});
        }
    }
    game_lights.SetSpots(std::move(spots));
}

RtBounce::ListLit RtBounce::ListSteady(const RtGameLights::Light& light, float brightness) {
    ListLit lit;
    // Never black: a lamp without colour counts as gone.
    const float pulse = std::clamp(light.pulse, 0.01f, 1.0f);
    for (size_t c = 0; c < 3; ++c) {
        lit.colour[c] = light.hue[c] * brightness * pulse;
        lit.specular[c] = lit.colour[c] * light.highlight_share;
    }
    return lit;
}

const RtLampMarks::Edit* RtBounce::LampEdit(KnownLamp& lamp) {
    if (lamp.mesh) {
        return nullptr;
    }
    const RtLampMarks::Look look = LampLook(lamp);
    if (!lamp.moving) {
        // A lamp that stays put is matched by position; the match is cached per table version.
        const std::array<float, 3> at{lamp.position_k[0], lamp.position_k[1], lamp.position_k[2]};
        const auto still_there = [&](int index) {
            const auto& e = lamp_marks.At(index);
            if (e.key != RtLampMarks::Key::Position) {
                return false;
            }
            float d2 = 0.0f;
            for (size_t c = 0; c < 3; ++c) {
                const float d = e.position[c] - at[c];
                d2 += d * d;
            }
            return d2 < RtLampMarks::Match * RtLampMarks::Match;
        };
        if (lamp.edit_version != lamp_marks.Version() ||
            (lamp.edit >= 0 && !still_there(lamp.edit))) {
            lamp.edit_version = lamp_marks.Version();
            lamp.edit = lamp_marks.Find(at);
        }
        if (lamp.edit >= 0) {
            return &lamp_marks.At(lamp.edit);
        }
    }
    // Then by its look: one kind of lamp placed many times, or a carried one. An edit of the
    // lamp's own (above) wins.
    if (const int index = lamp_marks.FindAlike(look); index >= 0) {
        return &lamp_marks.At(index);
    }
    // Then by shape: a short effect light (a gunshot's flash), not one of the map's lights.
    if (lamp_marks.AnyEffect() && lamp.drawn_records < EffectYoung && !lamp.listed &&
        !PlacedLight(lamp)) {
        if (const int index = lamp_marks.FindEffect(look); index >= 0) {
            return &lamp_marks.At(index);
        }
    }
    return nullptr;
}

void RtBounce::GameLampRequests() {
    using Key = RtLampMarks::Key;
    auto& s = BbSettings::Get();
    const auto is_effect = [&](KnownLamp& lamp) {
        return lamp.drawn_records < EffectYoung && !PlacedLight(lamp);
    };
    // The lamp in the table that the selection stands for: the nearest within Match of its
    // position, the latest effect light of its shape, or the carried light itself.
    const auto selected_lamp = [&]() -> KnownLamp* {
        KnownLamp* best = nullptr;
        if (!lamp_selection.valid) {
            return best;
        }
        if (lamp_selection.effect) {
            for (auto& known : known_lamps) {
                if (known.mesh || !is_effect(known) ||
                    !RtLampMarks::SameShape(LampLook(known), lamp_selection.look)) {
                    continue;
                }
                if (!best || known.last_seen > best->last_seen) {
                    best = &known;
                }
            }
            return best;
        }
        if (lamp_selection.carried) {
            for (auto& known : known_lamps) {
                if (!known.mesh && known.moving && known.id == lamp_selection.id) {
                    best = &known;
                }
            }
            return best;
        }
        float best_d2 = RtLampMarks::Match * RtLampMarks::Match;
        for (auto& known : known_lamps) {
            if (known.mesh || known.moving) {
                continue;
            }
            float d2 = 0.0f;
            for (size_t c = 0; c < 3; ++c) {
                const float d = known.position_k[c] - lamp_selection.position[c];
                d2 += d * d;
            }
            if (d2 < best_d2) {
                best_d2 = d2;
                best = &known;
            }
        }
        return best;
    };
    // The edit the selected lamp takes: its own, else the one shared by the lamps like it.
    const auto selected_edit = [&]() {
        if (!lamp_selection.valid) {
            return -1;
        }
        if (lamp_selection.effect) {
            return lamp_marks.FindEffect(lamp_selection.look);
        }
        if (!lamp_selection.carried) {
            if (const int own = lamp_marks.Find(lamp_selection.position); own >= 0) {
                return own;
            }
        }
        return lamp_marks.FindAlike(lamp_selection.look);
    };
    const auto edit_is_alike = [&](int index) {
        return index >= 0 && lamp_marks.At(index).key == Key::Alike;
    };
    const auto menu_values = [&](int index) {
        lamp_marks.Set(index, s.rt_lamp_edit_intensity, s.rt_lamp_edit_reach,
                       {s.rt_lamp_edit_r, s.rt_lamp_edit_g, s.rt_lamp_edit_b},
                       s.rt_lamp_edit_steady,
                       RtLampMarks::Fill(std::clamp(s.rt_lamp_edit_fill.load(), 0, 2)),
                       s.rt_lamp_edit_keep_colour, s.rt_lamp_edit_keep_intensity);
    };
    bool changed = false;
    // The overlay's right-click (each one). -1 means it met no game lamp's marker, which deselects.
    if (const int serial = s.rt_lamp_pick_serial.load(); serial != lamp_pick_serial) {
        lamp_pick_serial = serial;
        const int pick = s.rt_lamp_pick.load();
        KnownLamp* lamp = nullptr;
        for (auto& known : known_lamps) {
            if (pick >= 0 && known.id == u32(pick) && !known.mesh) {
                lamp = &known;
            }
        }
        const bool effect = lamp && is_effect(*lamp);
        if (lamp) {
            lamp_selection.valid = true;
            lamp_selection.effect = effect;
            lamp_selection.carried = !effect && lamp->moving;
            lamp_selection.position = {lamp->position_k[0], lamp->position_k[1],
                                       lamp->position_k[2]};
            lamp_selection.look = LampLook(*lamp);
            lamp_selection.id = lamp->id;
            lamp_selection.radius = lamp_selection.look.radius;
            changed = true;
            const auto& look = lamp_selection.look;
            std::printf("RT lamps: edit: lamp %zu (id %u) at (%.2f %.2f %.2f) selected%s, the "
                        "game's radius %.1f m, colour (%.2f %.2f %.2f), hue (%.2f %.2f %.2f), "
                        "brightest so far %.2f, family %s, drawn %llu records%s\n",
                        size_t(lamp - known_lamps.data()), lamp->id, lamp_selection.position[0],
                        lamp_selection.position[1], lamp_selection.position[2],
                        effect                   ? " as an effect light (by its shape)"
                        : lamp_selection.carried ? " as a carried light (by its look)"
                                                 : "",
                        look.radius,
                        lamp->colour[0], lamp->colour[1], lamp->colour[2], look.hue[0],
                        look.hue[1], look.hue[2], look.brightness, look.family_b ? "B" : "A",
                        (unsigned long long)lamp->drawn_records,
                        LampEdit(*lamp) ? ", edited" : "");
            // Log the sprite lights near it and whether one takes its place.
            for (const RtSpriteLights::Source& source : sprite_lights.Sources()) {
                const float d = BoxDistance(source.low, source.high, lamp->position_k.data());
                if (d < SpriteReplaces()) {
                    std::printf("RT lamps: edit:   sprite source %u of texture %016llx %.2f m "
                                "from it: %u sprites, size %.2f m, fade %.2f%s%s%s, age %.1f s; "
                                "%s\n",
                                source.id, static_cast<unsigned long long>(source.texture.key),
                                d, source.sprites, source.size, source.fade,
                                source.drawn ? ", drawn" : ", not drawn",
                                source.steady ? ", steady" : "", source.moving ? ", carried" : "",
                                source.age,
                                SpriteReplaces(*lamp, source.low, source.high, d)
                                    ? "it replaces this lamp"
                                    : "this lamp is held: it keeps its light");
                }
            }
        } else if (lamp_selection.valid) {
            lamp_selection.valid = false;
            changed = true;
            std::printf("RT lamps: edit: no lamp selected\n");
        }
    }
    // A lamp picked while fading in grows brighter after the pick. Its look follows its peak,
    // so an Alike edit made for it is keyed by the brightest it has been.
    KnownLamp* lamp = selected_lamp();
    if (lamp && !lamp_selection.effect) {
        lamp_selection.look.brightness = std::max(lamp_selection.look.brightness, lamp->peak);
    }
    // The menu's request for the selected lamp, by its key: the lamp need not be in the table.
    if (const int action = s.rt_lamp_action.exchange(0); action != 0 && lamp_selection.valid) {
        const auto& at = lamp_selection.position;
        const auto& look = lamp_selection.look;
        const auto describe_look = [&] {
            return fmt::format("hue ({:.2f} {:.2f} {:.2f}) brightness {:.2f} radius {:.1f} m "
                               "family {}",
                               look.hue[0], look.hue[1], look.hue[2], look.brightness,
                               look.radius, look.family_b ? "B" : "A");
        };
        const auto describe = [&] {
            if (lamp_selection.effect) {
                return "effect light " + describe_look();
            }
            if (edit_is_alike(selected_edit())) {
                return "every lamp of " + describe_look();
            }
            return fmt::format("lamp id {} at ({:.2f} {:.2f} {:.2f})", lamp_selection.id, at[0],
                               at[1], at[2]);
        };
        if ((action & BbSettings::LampActionRemove) != 0) {
            if (const int index = selected_edit(); index >= 0) {
                const std::string what = describe();
                lamp_marks.Remove(index);
                lamp_marks.Save();
                changed = true;
                std::printf("RT lamps: edit: %s back to the game's light (%zu edits)\n",
                            what.c_str(), lamp_marks.Size());
            }
        }
        // Apply the selected lamp's edit to every lamp like it. Its own edit is removed, so it
        // takes the shared one too.
        if ((action & BbSettings::LampActionAlike) != 0 && !lamp_selection.effect) {
            if (look.brightness <= 0.0f) {
                std::printf("RT lamps: edit: lamp id %u has never been lit: no brightness "
                            "to tell the lamps like it by\n",
                            lamp_selection.id);
            } else {
                if (const int own = lamp_selection.carried ? -1 : lamp_marks.Find(at); own >= 0) {
                    lamp_marks.Remove(own);
                }
                menu_values(lamp_marks.EnsureAlike(look));
                lamp_marks.Save();
                changed = true;
                std::printf("RT lamps: edit: applied to %s (%zu edits)\n", describe().c_str(),
                            lamp_marks.Size());
            }
        }
        // Take the selected lamp out of the shared edit: it gets an edit of its own that
        // starts from the shared one's values.
        if ((action & BbSettings::LampActionOwn) != 0 && !lamp_selection.effect &&
            !lamp_selection.carried) {
            if (const int shared = selected_edit(); edit_is_alike(shared)) {
                const RtLampMarks::Edit from = lamp_marks.At(shared);
                lamp_marks.Set(lamp_marks.Ensure(at), from.intensity, from.reach, from.tint,
                               false, from.fill, from.keep_colour, from.keep_intensity);
                lamp_marks.Save();
                changed = true;
                std::printf("RT lamps: edit: %s edited on its own from here (%zu edits)\n",
                            describe().c_str(), lamp_marks.Size());
            }
        }
        if ((action & BbSettings::LampActionLive) != 0) {
            // A carried light has no position to key an edit by, so its edit goes by its look.
            int index = selected_edit();
            if (index < 0 && lamp_selection.effect) {
                index = lamp_marks.EnsureEffect(look);
            } else if (index < 0 && lamp_selection.carried) {
                index = look.brightness > 0.0f ? lamp_marks.EnsureAlike(look) : -1;
            } else if (index < 0) {
                index = lamp_marks.Ensure(at);
            }
            menu_values(index);
        }
        if ((action & BbSettings::LampActionSave) != 0) {
            lamp_marks.Save();
            if (const int index = selected_edit(); index >= 0) {
                const auto& e = lamp_marks.At(index);
                std::printf("RT lamps: edit: %s: intensity %.2fx, reach %s, tint (%.2f %.2f "
                            "%.2f)%s%s%s saved (%zu edits)\n",
                            describe().c_str(), e.intensity,
                            e.reach > 0.0f ? fmt::format("{:.1f} m", e.reach).c_str()
                                           : "the game's",
                            e.tint[0], e.tint[1], e.tint[2],
                            e.fill == RtLampMarks::Fill::Yes  ? ", a fill light"
                            : e.fill == RtLampMarks::Fill::No ? ", not a fill light"
                                                              : "",
                            e.keep_colour ? ", keeps its colour under a sprite light" : "",
                            e.keep_intensity ? ", multiplies the sprite light's intensity" : "",
                            lamp_marks.Size());
            }
        }
    }
    // Publish the selection to the menu.
    if (lamp) {
        lamp_selection.id = lamp->id;
        lamp_selection.radius = LampLook(*lamp).radius;
        const auto& c = lamp->last_seen == records ? lamp->colour : lamp->colour_avg;
        lamp_selection.brightness = std::max({c[0], c[1], c[2]});
    }
    const int edit = selected_edit();
    const bool alike = edit_is_alike(edit);
    // Count the lamps in the table like the selected one, itself included: those its shared
    // edit reaches, or would reach.
    const RtLampMarks::Look& kind = alike ? lamp_marks.At(edit).look : lamp_selection.look;
    int lamps_alike = 0;
    if (lamp_selection.valid && !lamp_selection.effect) {
        for (const auto& known : known_lamps) {
            lamps_alike += !known.mesh && RtLampMarks::Alike(LampLook(known), kind);
        }
    }
    s.rt_lamp_sel_valid = lamp_selection.valid ? 1 : 0;
    s.rt_lamp_sel_effect = lamp_selection.valid && lamp_selection.effect ? 1 : 0;
    s.rt_lamp_sel_carried = lamp_selection.valid && lamp_selection.carried ? 1 : 0;
    s.rt_lamp_sel_alike = alike ? 1 : 0;
    s.rt_lamp_sel_lamps_alike = lamps_alike;
    s.rt_lamp_sel_family = lamp_selection.look.family_b ? 1 : 0;
    s.rt_lamp_sel_hue_r = lamp_selection.look.hue[0];
    s.rt_lamp_sel_hue_g = lamp_selection.look.hue[1];
    s.rt_lamp_sel_hue_b = lamp_selection.look.hue[2];
    s.rt_lamp_sel_slot = lamp ? int(lamp - known_lamps.data()) : -1;
    s.rt_lamp_sel_id = int(lamp_selection.id);
    s.rt_lamp_sel_drawn = lamp && lamp->last_seen == records ? 1 : 0;
    s.rt_lamp_sel_edited = edit >= 0 ? 1 : 0;
    s.rt_lamp_sel_replaced = lamp && lamp->replaced > 0.0f ? 1 : 0;
    s.rt_lamp_sel_radius = lamp_selection.radius;
    s.rt_lamp_sel_brightness = lamp_selection.brightness;
    if (edit >= 0) {
        const auto& e = lamp_marks.At(edit);
        s.rt_lamp_sel_intensity = e.intensity;
        s.rt_lamp_sel_reach = e.reach;
        s.rt_lamp_sel_r = e.tint[0];
        s.rt_lamp_sel_g = e.tint[1];
        s.rt_lamp_sel_b = e.tint[2];
        s.rt_lamp_sel_steady = e.steady ? 1 : 0;
        s.rt_lamp_sel_fill = int(e.fill);
        s.rt_lamp_sel_keep_colour = e.keep_colour ? 1 : 0;
        s.rt_lamp_sel_keep_intensity = e.keep_intensity ? 1 : 0;
    } else {
        s.rt_lamp_sel_steady = 0;
        s.rt_lamp_sel_fill = 0;
        s.rt_lamp_sel_keep_colour = 0;
        s.rt_lamp_sel_keep_intensity = 0;
        s.rt_lamp_sel_intensity = 1.0f;
        s.rt_lamp_sel_reach = 0.0f;
        s.rt_lamp_sel_r = s.rt_lamp_sel_g = s.rt_lamp_sel_b = 1.0f;
    }
    s.rt_lamp_count = int(lamp_marks.Size());
    {
        const int placed =
            lamp_selection.valid && !lamp_selection.effect && !lamp_selection.carried
                ? placed_lights.Near(lamp_selection.position)
                : -1;
        s.rt_lamp_sel_fill_rule = placed < 0 ? -1 : placed_lights.At(placed).fill ? 1 : 0;
    }
    if (changed) {
        ++s.rt_lamp_sel_serial;
    }
}

std::string RtBounce::PlacedText(KnownLamp& lamp) {
    if (lamp.mesh && lamp.user_placed && lamp.distant) {
        return fmt::format("a long distance light placed in the area (light {}{})", lamp.placed_id,
                           lamp.key ? "" : ", past the ones with a kept slot");
    }
    if (lamp.mesh && lamp.user_placed) {
        return fmt::format("a light placed on cache entry {}", lamp.mesh_entry);
    }
    if (lamp.mesh && lamp.sprite) {
        return fmt::format("a sprite light (source {}, {} sprite{})", lamp.sprite_id, lamp.members,
                           lamp.members == 1 ? "" : "s");
    }
    if (lamp.mesh) {
        return fmt::format("a marked point light ({} marked mesh{}, the first cache entry {})",
                           lamp.members, lamp.members == 1 ? "" : "es", lamp.mesh_entry);
    }
    const RtPlacedLights::Light* placed = PlacedLight(lamp);
    if (!placed) {
        return placed_lights.Size() ? "no placed light there (an effect's light)"
                                    : "the map's light files not read";
    }
    const auto& l = placed->light;
    return fmt::format("placed light #{} of {}{} (radius {:.1f} m, colour {:.2f} {:.2f} {:.2f})",
                       l.entry, placed->file, l.name.empty() ? "" : " \"" + l.name + "\"",
                       l.radius, l.colour[0], l.colour[1], l.colour[2]);
}

void RtBounce::MergePointLights(const std::vector<RtMeshMarks::PointLightAt>& lights) {
    // Hash the input: the light files' version, the fill rule's state and each light's entry,
    // flags, position, intensity, reach, colour and panel shape. Unchanged input is skipped.
    u64 signature = 0xcbf29ce484222325ull ^ placed_lights.Version();
    const auto mix = [&](u64 v) { signature = (signature ^ v) * 0x100000001b3ull; };
    mix(fill_version);
    mix(fill_out);
    for (const auto& l : lights) {
        mix(l.entry);
        mix((l.placed ? 1u : 0u) | (l.distant ? 2u : 0u) | (l.panel ? 4u : 0u) |
            (l.beam ? 8u : 0u));
        mix(u64(u32(l.placed_id)));
        for (const float v : {l.position[0], l.position[1], l.position[2], l.intensity, l.reach,
                              l.colour[0], l.colour[1], l.colour[2]}) {
            mix(std::bit_cast<u32>(v));
        }
        if (l.panel) {
            for (const float v :
                 {l.width, l.height, l.facing[0], l.facing[1], l.facing[2], l.turn}) {
                mix(std::bit_cast<u32>(v));
            }
        }
    }
    mix(lights.size());
    if (signature == mesh_signature) {
        return;
    }
    mesh_signature = signature;
    const auto distance2 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        return dx * dx + dy * dy + dz * dz;
    };
    // A copy near a light of the map's files is left to that light. The rest are taken in a
    // fixed order (along x) so the groups do not depend on the camera: a lamp keeps its slot
    // and learned glow until a copy near it comes or goes. Placed lights are not merged (below).
    std::vector<const RtMeshMarks::PointLightAt*> order;
    order.reserve(lights.size());
    u32 near_placed = 0;
    size_t user_placed = 0, beams = 0;
    for (const auto& l : lights) {
        // (A placed beam is no lamp: WriteWindowLights gives it a window light's slot.)
        if (l.beam) {
            ++beams;
            continue;
        }
        if (l.placed) {
            ++user_placed;
            continue;
        }
        // Not left to a fill light that takes no slot.
        if (const int game = placed_lights.Near(l.position, MeshLightNearGame);
            game >= 0 && !(fill_out && placed_lights.At(game).fill)) {
            ++near_placed;
            continue;
        }
        order.push_back(&l);
    }
    std::ranges::sort(order, [](const auto* a, const auto* b) {
        return a->position != b->position ? a->position < b->position : a->entry < b->entry;
    });
    struct Group {
        std::array<float, 3> seed; ///< position of its first copy
        std::array<double, 3> sum{};
        double weight = 0.0; ///< sum of the intensities
        std::array<double, 3> colour{};
        float reach = 0.0f;
        u32 members = 0, entry = 0;
    };
    std::vector<Group> groups;
    std::vector<const RtMeshMarks::PointLightAt*> kept;
    u32 twice = 0;
    float largest = 0.0f;
    for (const auto* l : order) {
        // One mesh cached twice (two entries of one placement) counts once. Only the kept
        // copies just before it along x need checking.
        bool same = false;
        for (auto it = kept.rbegin();
             !same && it != kept.rend() && (*it)->position[0] > l->position[0] - MeshLightSame;
             ++it) {
            same = distance2((*it)->position, l->position) < MeshLightSame * MeshLightSame;
        }
        if (same) {
            ++twice;
            continue;
        }
        kept.push_back(l);
        largest = std::max(largest, l->size);
        // Join the group whose first copy is nearest, within MeshLightMerge. Groups start in
        // x order, so only the last ones can be in range.
        Group* group = nullptr;
        float best = MeshLightMerge * MeshLightMerge;
        for (auto it = groups.rbegin();
             it != groups.rend() && it->seed[0] >= l->position[0] - MeshLightMerge; ++it) {
            if (const float d2 = distance2(it->seed, l->position); d2 < best) {
                best = d2;
                group = &*it;
            }
        }
        if (!group) {
            group = &groups.emplace_back();
            group->seed = l->position;
            group->entry = l->entry;
        }
        const double w = std::max(l->intensity, 1e-3f);
        for (int c = 0; c < 3; ++c) {
            group->sum[c] += w * l->position[c];
            group->colour[c] += l->colour[c];
        }
        group->weight += w;
        group->reach = std::max(group->reach, l->reach);
        ++group->members;
    }
    // A group shines from the intensity-weighted centre of its copies with their summed light
    // (five candles, five flames), as far as its farthest-reaching copy.
    mesh_lamps.clear();
    for (const auto& g : groups) {
        MeshLamp lamp;
        for (int c = 0; c < 3; ++c) {
            lamp.world[c] = float(g.sum[c] / g.weight);
            lamp.colour[c] = CandleBrightness * float(g.colour[c]);
        }
        const float reach = std::max(g.reach, 0.1f);
        lamp.world[3] = 1.0f / (reach * reach);
        lamp.members = g.members;
        lamp.entry = g.entry;
        mesh_lamps.push_back(lamp);
    }
    // Placed lights get one lamp each, exactly where they were put. The first long distance
    // lights (RtAreaLights::DistantMax) are key lights: they take a slot before every other lamp.
    u32 distant_lights = 0;
    for (const auto& l : lights) {
        if (!l.placed || l.beam) {
            continue;
        }
        MeshLamp lamp;
        lamp.distant = l.distant;
        lamp.key = l.distant && distant_lights++ < RtAreaLights::DistantMax;
        for (int c = 0; c < 3; ++c) {
            lamp.world[c] = l.position[c];
            lamp.colour[c] = CandleBrightness * l.colour[c];
        }
        const float reach = std::max(l.reach, 0.1f);
        lamp.world[3] = 1.0f / (reach * reach);
        if (l.panel) {
            // An area light reaches `reach` from every point of its rectangle, so the lamp's
            // sphere (the shader's cull, the contest for slots) must hold the whole of it.
            float half_diagonal = 0.0f;
            lamp.shape = PanelShape(l, reach, half_diagonal);
            const float cull = reach + half_diagonal;
            lamp.world[3] = 1.0f / (cull * cull);
        }
        lamp.members = 1;
        lamp.entry = l.entry;
        lamp.user_placed = true;
        lamp.placed_id = l.placed_id;
        mesh_lamps.push_back(lamp);
    }
    // Logged when the copies or the lamps change in number (not while a slider moves).
    if ((lights.size() != mesh_logged_copies || mesh_lamps.size() != mesh_logged_lamps) &&
        mesh_merge_lines < 400) {
        ++mesh_merge_lines;
        mesh_logged_copies = lights.size();
        mesh_logged_lamps = mesh_lamps.size();
        std::printf("RT lamps: point lights: %zu placed lights and %zu marked meshes in the "
                    "scene -> %zu lights (%zu merged into a nearer one within %.2f m, %u the same "
                    "mesh cached twice, %u left to a light of the map's files within %.1f m); "
                    "the largest marked mesh %.2f m across; %zu placed beams beside them\n",
                    user_placed, lights.size() - user_placed - beams, mesh_lamps.size(),
                    kept.size() - groups.size(), MeshLightMerge, twice, near_placed,
                    MeshLightNearGame, largest, beams);
    }
}

bool RtBounce::Reserve(u32 cells) {
    if (capacity >= cells) {
        return true;
    }
    const auto retire = [this](std::unique_ptr<RtBuffer>& buffer) {
        // The previous buffer may still be used by a frame in flight.
        if (buffer) {
            scheduler.DeferOperation([old = std::shared_ptr<RtBuffer>(std::move(buffer))] {});
        }
    };
    retire(scene);
    retire(scene_full);
    retire(reflect_raw);
    retire(reflect_hit);
    retire(pane_cells);
    retire(reflect_scratch);
    retire(reflect_history[0]);
    retire(reflect_history[1]);
    retire(pre_effects);
    retire(eye_partials);
    const vk::DeviceSize bytes = vk::DeviceSize(cells) * 16;
    pre_effects = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    // One vec2 per 8 x 8 capture workgroup, with room for a row and a column of partial groups.
    eye_partials = RtBuffer::Create(instance, vk::DeviceSize(cells / 64 + 4096) * 8, {},
                                    RtBuffer::Memory::Device);
    pre_effects_frame = ~0ull;
    scene = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    scene_full = RtBuffer::Create(instance, bytes * 2, {}, RtBuffer::Memory::Device); // 8 B a pixel
    scene_valid = false;
    reflect_raw = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    reflect_hit = RtBuffer::Create(instance, vk::DeviceSize(cells) * 4, {},
                                   RtBuffer::Memory::Device);
    pane_cells = RtBuffer::Create(instance, vk::DeviceSize(cells) * 4, {},
                                  RtBuffer::Memory::Device);
    reflect_scratch = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    reflect_history[0] = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    reflect_history[1] = RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
    capacity = scene && scene_full && reflect_raw && reflect_hit && pane_cells &&
                       reflect_scratch && reflect_history[0] && reflect_history[1] &&
                       pre_effects && eye_partials
                   ? cells
                   : 0;
    camera_valid = false;
    reflect_history_valid = false;
    return capacity != 0;
}

bool RtBounce::ReserveFinalReflectionHistory(vk::DeviceSize bytes) {
    if (reflect_final_history[0] && reflect_final_history[0]->size >= bytes) {
        return true;
    }
    if (reflect_final_failed_bytes == bytes) {
        return false;
    }
    std::array history{
        RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device),
        RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device),
    };
    if (!history[0] || !history[1]) {
        reflect_final_failed_bytes = bytes;
        std::printf("RT reflect: could not allocate final history, using unfiltered reflections\n");
        return false;
    }
    // Both buffers can still be in use by previously submitted frames.
    for (auto& buffer : reflect_final_history) {
        if (buffer) {
            scheduler.DeferOperation([old = std::shared_ptr<RtBuffer>(std::move(buffer))] {});
        }
    }
    reflect_final_history = std::move(history);
    reflect_final_failed_bytes = 0;
    return true;
}

bool RtBounce::ReservePath(u32 pixels) {
    if (path_capacity >= pixels) {
        return true;
    }
    const auto retire = [this](std::unique_ptr<RtBuffer>& buffer) {
        // The previous buffer may still be used by a frame in flight.
        if (buffer) {
            scheduler.DeferOperation([old = std::shared_ptr<RtBuffer>(std::move(buffer))] {});
        }
    };
    retire(path_raw);
    retire(path_spec_raw);
    retire(path_close);
    for (auto& buffer : path_history) {
        retire(buffer);
    }
    for (auto& buffer : path_filter) {
        retire(buffer);
    }
    const vk::DeviceSize n = pixels;
    path_raw = RtBuffer::Create(instance, n * 16, {}, RtBuffer::Memory::Device);
    path_spec_raw = RtBuffer::Create(instance, n * 8, {}, RtBuffer::Memory::Device);
    for (auto& buffer : path_history) {
        buffer = RtBuffer::Create(instance, n * PathHistoryRecordBytes, {}, RtBuffer::Memory::Device);
    }
    path_filter[0] = RtBuffer::Create(instance, n * 16, {}, RtBuffer::Memory::Device);
    path_filter[1] = RtBuffer::Create(instance, n * 16, {}, RtBuffer::Memory::Device);
    // The list of close hits has room for a quarter of the pixels' paths. A path that does
    // not fit continues in place.
    path_close_capacity = std::max(pixels / 4, 64u);
    const vk::DeviceSize close_bytes = CloseHeaderBytes + path_close_capacity * CloseRecordBytes;
    path_close = RtBuffer::Create(instance, close_bytes,
                                  vk::BufferUsageFlagBits::eIndirectBuffer |
                                      vk::BufferUsageFlagBits::eTransferDst,
                                  RtBuffer::Memory::Device);
#ifndef BB_PT_PUBLIC
    rr_history_valid = false;
    restir_history_valid = false;
#endif
    path_capacity = path_raw && path_spec_raw && path_history[0] && path_history[1] &&
                            path_filter[0] && path_filter[1] && path_close
                        ? pixels
                        : 0;
    path_history_valid = false;
    std::printf("RT path: buffers for %u pixels (%.0f MiB)%s\n", pixels,
                double(n * (16 + 8 + 2 * PathHistoryRecordBytes + 2 * 16) + close_bytes) /
                    (1024.0 * 1024.0),
                path_capacity ? "" : ", creation failed");
    return path_capacity != 0;
}

void RtBounce::NoteFlashes(const std::vector<size_t>& onsets, u32 onset_count,
                           const std::array<float, 4>& camera) {
    if (onsets.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (onset_count > FlashCrowd) {
        fog_punch_crowded += u32(onsets.size());
        return;
    }
    const auto peak = [](const std::array<float, 3>& c) { return std::max({c[0], c[1], c[2]}); };
    // Strongest first, so a muzzle flash and its hit first drawn in the same record pair up.
    std::vector<size_t> order = onsets;
    std::ranges::sort(order, std::greater{},
                      [&](size_t i) { return peak(known_lamps[i].colour); });
    for (const size_t i : order) {
        KnownLamp& known = known_lamps[i];
        FogPunch punch;
        punch.at = {known.position_k[0], known.position_k[1], known.position_k[2]};
        if (std::ranges::any_of(steady_spots, [&](const std::array<float, 3>& spot) {
                return Apart(spot, punch.at) < FlashSteadyNear;
            })) {
            ++fog_punch_steady;
            continue;
        }
        punch.strength = peak(known.colour);
        for (int c = 0; c < 3; ++c) {
            punch.tint[c] = known.colour[c] / std::max(punch.strength, 1e-6f);
        }
        punch.to = punch.at;
        punch.radius = 1.0f / std::sqrt(std::max(known.position_k[3], 1e-6f));
        punch.strength_used = punch.strength;
        punch.radius_used = punch.radius;
        punch.born = now;
        punch.record = records;
        punch.lamp_id = known.id;
        punch.blast = known.blast;
        // A blast (BlastWidest) punches in full whatever its brightness at its first draw, and
        // throws the air above it upward (unless impacts push the fog sideways). For the log,
        // look for the thrown object's own light: a small carried light drawn nearby in the
        // last records, such as a Molotov's in flight.
        std::string thrown;
        if (punch.blast) {
            punch.strength_used = FogPunchFull;
            punch.push = {0.0f, BlastLift, 0.0f};
            float nearest = 1e9f;
            u64 since = 0;
            for (size_t j = 0; j < known_lamps.size(); ++j) {
                const KnownLamp& other = known_lamps[j];
                if (j == i || other.mesh || !other.moving || other.last_seen == 0 ||
                    records - other.last_seen > 30 ||
                    1.0f / std::sqrt(std::max(other.position_k[3], 1e-6f)) > FlashWidest) {
                    continue;
                }
                const float d = Apart(
                    {other.position_k[0], other.position_k[1], other.position_k[2]}, punch.at);
                if (d < nearest) {
                    nearest = d;
                    since = records - other.last_seen;
                }
            }
            thrown = nearest < 1e8f
                         ? fmt::format("; a small carried light {:.1f} m from it, drawn {} "
                                       "records ago",
                                       nearest, since)
                         : std::string("; no small carried light known");
        }
        // Its muzzle flash: the latest unpaired, stronger flash of the same tint, from a little
        // way off up to a long shot's range, at most FlashPairRecords records before it.
        FogPunch* muzzle = nullptr;
        for (auto it = fog_punches.rbegin(); !punch.blast && it != fog_punches.rend(); ++it) {
            if (it->paired || it->hit || it->blast || it->burst || it->projectile ||
                records - it->record > FlashPairRecords ||
                punch.strength > FlashPairWeaker * it->strength) {
                continue;
            }
            // The tints match exactly for the guns: a pistol's muzzle flash and its hit are
            // both 1 0.50 0.25, while weapon sparks are 1 0.71 0.38.
            bool same_tint = true;
            for (int c = 0; c < 3; ++c) {
                same_tint &= std::abs(it->tint[c] - punch.tint[c]) < FlashPairTint;
            }
            const float d = Apart(it->at, punch.at);
            if (same_tint && d >= FlashPairNearest && d <= FlashPairFarthest) {
                muzzle = &*it;
                break;
            }
        }
        if (muzzle) {
            const float d = Apart(muzzle->at, punch.at);
            muzzle->paired = true;
            muzzle->to = punch.at;
            muzzle->paired_at = now;
            punch.hit = true;
            for (int c = 0; c < 3; ++c) {
                punch.push[c] = (punch.at[c] - muzzle->at[c]) / d;
            }
            // The hit punches as hard and as wide as its shot, because its own light is half
            // as strong as the muzzle flash and smaller.
            punch.strength_used = muzzle->strength;
            punch.radius_used = std::max(punch.radius, muzzle->radius);
            ++fog_punch_paired;
        }
        known.punched = true;
        ++fog_punch_flashes;
        if (fog_punch_lines < 300) {
            ++fog_punch_lines;
            const std::string pair =
                punch.blast ? thrown
                : muzzle    ? fmt::format("; the hit of lamp id {}'s flash {:.1f} m before it, "
                                          "{} records ago: a channel between them",
                                          muzzle->lamp_id, Apart(muzzle->at, punch.at),
                                          records - muzzle->record)
                            : std::string();
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: shot: lamp %zu (id %u) at (%.2f %.2f %.2f), radius %.1f m, "
                            "colour (%.2f %.2f %.2f), %.1f m from the camera: %s, it punches "
                            "the fog%s\n",
                            i, known.id, punch.at[0], punch.at[1], punch.at[2], punch.radius,
                            known.colour[0], known.colour[1], known.colour[2],
                            std::hypot(punch.at[0] - camera[0], punch.at[1] - camera[1],
                                       punch.at[2] - camera[2]),
                            punch.blast ? "a blast" : "a flash", pair.c_str());
            }
        }
        punch.ball = FlashBall(punch.radius_used);
        punch.ball_at = punch.at;
        punch.grown = now;
        fog_punches.push_back(punch);
    }
}

void RtBounce::NoteProjectiles(const std::array<float, 4>& camera) {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(projectile_tracks,
                  [&](const ProjectileTrack& track) { return records - track.record > 2; });
    for (KnownLamp& known : known_lamps) {
        const float radius = 1.0f / std::sqrt(std::max(known.position_k[3], 1e-6f));
        if (known.last_seen != records || known.mesh || !known.moving ||
            radius > ProjectileWidest || PlacedLight(known)) {
            continue;
        }
        const std::array<float, 3> at{known.position_k[0], known.position_k[1],
                                      known.position_k[2]};
        const std::array<float, 3> eye{camera[0], camera[1], camera[2]};
        auto track = std::ranges::find(projectile_tracks, known.id, &ProjectileTrack::id);
        if (track == projectile_tracks.end()) {
            projectile_tracks.push_back({known.id, at, at, {}, eye, records, 0, false});
            continue;
        }
        if (track->record == records) {
            continue;
        }
        // The step in the world and the step relative to the camera. A light the player
        // carries moves with the camera; a still one moves only relative to it.
        std::array<float, 3> step, against;
        for (int c = 0; c < 3; ++c) {
            step[c] = at[c] - track->last[c];
            against[c] = step[c] - (eye[c] - track->camera[c]);
        }
        const float length = std::hypot(step[0], step[1], step[2]);
        if (length >= ProjectileStep &&
            std::hypot(against[0], against[1], against[2]) >= ProjectileStep) {
            std::array<float, 3> way;
            for (int c = 0; c < 3; ++c) {
                way[c] = step[c] / length;
            }
            const float straight =
                way[0] * track->way[0] + way[1] * track->way[1] + way[2] * track->way[2];
            if (track->steps == 0 || straight < ProjectileStraight) {
                track->steps = 0;
                track->from = track->last;
                track->flying = false;
            }
            ++track->steps;
            track->way = way;
        } else {
            track->steps = 0;
            track->flying = false;
        }
        track->last = at;
        track->camera = eye;
        track->record = records;
        // A swung weapon's light moves fast too, but not this far in a straight line.
        if (track->steps < ProjectileSteps ||
            (!track->flying && Apart(track->from, at) < ProjectileReach)) {
            continue;
        }
        // A flying light: its fog punch follows its path from where the straight steps began.
        auto punch = std::ranges::find_if(fog_punches, [&](const FogPunch& p) {
            return p.projectile && !p.streak_ended && p.lamp_id == known.id;
        });
        if (!track->flying || punch == fog_punches.end()) {
            track->flying = true;
            FogPunch flies;
            flies.projectile = true;
            flies.at = flies.to = flies.streak_sent = track->from;
            flies.radius = flies.radius_used = radius;
            flies.strength = flies.strength_used = FogPunchFull;
            flies.born = flies.grown = now;
            flies.record = records;
            flies.lamp_id = known.id;
            fog_punches.push_back(flies);
            punch = std::prev(fog_punches.end());
            ++fog_projectiles;
        }
        punch->streak_head = at;
        punch->streak_seen = now;
        ++punch->streak_frames;
    }
    // A flight ends after StreakGone seconds without a move.
    for (FogPunch& punch : fog_punches) {
        if (!punch.projectile || punch.streak_ended ||
            std::chrono::duration<float>(now - punch.streak_seen).count() <= StreakGone) {
            continue;
        }
        punch.streak_ended = true;
        if (fog_punch_lines < 300) {
            ++fog_punch_lines;
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: a flying light (lamp id %u, radius %.1f m) from (%.2f %.2f %.2f) "
                            "flew %.1f m over %u records to (%.2f %.2f %.2f)\n",
                            punch.lamp_id, punch.radius, punch.at[0], punch.at[1], punch.at[2],
                            Apart(punch.at, punch.streak_head), punch.streak_frames + ProjectileSteps,
                            punch.streak_head[0], punch.streak_head[1], punch.streak_head[2]);
            }
        }
    }
}

bool RtBounce::Record(VideoCore::ImageId diffuse_id, VideoCore::ImageId albedo_id,
                      VideoCore::ImageId depth_id, const CameraMotion::View& view,
                      vk::AccelerationStructureKHR tlas, const Options& options) {
    const bool precise_reflections = options.reflect && options.reflect_origins;
    if (precise_reflections != reflect_origins) {
        // Discard both reflection histories before reading either one with the new origins.
        reflect_history_valid = false;
        reflect_final_history_valid = false;
#ifndef BB_PT_PUBLIC
        reflect_origins_transition_tick = scheduler.CurrentTick();
#endif
        reflect_origins = precise_reflections;
    }
    // Only a successful dispatch can supply history to the next frame. The first frame
    // since the previous Record is normal, and additional frames mean one was skipped.
    const bool missed_frame = frames_without_record > 1;
    bool final_history_available = reflect_final_history_valid && !missed_frame;
    reflect_final_history_valid = false;
    if (!options.stable_reflections) {
        reflect_final_failed_bytes = 0;
    }
    // The previous density can contain mist from the old mode. Discard it before the
    // particle lighting or fog reuses it, keeping the separate relit smoke history.
    if (fog_options.reactive_mist != options.fog.reactive_mist) {
        fog_history_valid = false;
        fog_mist_held = false;
        fog_shape_resolve = ~0ull;
    }
    // Restart airflow and its sources together so no old disturbances carry across the switch.
    if (FogPhysicsActive() != options.fog.PhysicsActive()) {
        fog_flow_ran = false;
        fog_history_valid = false;
        fog_punches.clear();
        streaks_drawn.clear();
        sparks_drawn.clear();
        gun_shots.clear();
        gun_muzzles.clear();
        projectile_tracks.clear();
    }
    // Paired samples share lighting and lamp visibility across layers. Drop their history
    // before any early return or particle lighting can reuse it at a different depth.
    if (options.fog.pair_near_layers != fog_options.pair_near_layers ||
        (options.fog.pair_near_layers &&
         (options.fog.distance != fog_options.distance || options.fog.quality != fog_options.quality))) {
        fog_history_valid = false;
    }
    // A new grid size changes both the buffer offsets and the density left in the froxels.
    // Invalidate both histories before any early return or fog lighting reads the old density.
    if (options.fog.PhysicsActive() && fog_options.physics_area != options.fog.physics_area) {
        fog_flow_ran = false;
        fog_history_valid = false;
    }
    // Cleared here and set again once FlagPathSpec is decided below.
    path_owns_lighting = false;
    // A fresh start (docs/RT_SHADOWS.md, "Frozen bright light after a load"): about 30 frames
    // without a Record mean the scene was gone (a loading screen), and the menu can ask for
    // one. The request stays latched until a Record runs, so an early return cannot lose it.
    pending_fresh_start =
        pending_fresh_start || frames_without_record > 30 || options.restart;
    frames_without_record = 0;
    // Rays that gave up at MaxCandidates (rt_bounce.comp), logged as the count grows.
    if (stats) {
        const auto* st = static_cast<const volatile u32*>(stats->mapped);
        const u32 floods = st[77];
        if (floods != floods_logged && frame_index >= floods_next) {
            std::printf("RT bounce: %u rays gave up after 256 non-opaque candidates (+%u); last: "
                        "custom index %u geometry %u primitive %u\n",
                        floods, floods - floods_logged, st[78] & 0xffffffu, st[78] >> 24, st[79]);
            floods_logged = floods;
            floods_next = frame_index + 60;
        }
    }
    if (problem || !diffuse_id || !albedo_id || !depth_id || !view.valid || !tlas) {
        NoteNotTraced(problem       ? problem
                      : !diffuse_id ? "no ambient pass (its light target)"
                      : !albedo_id  ? "no G-buffer albedo"
                      : !depth_id   ? "no scene depth"
                      : !view.valid ? "no camera"
                                    : "no TLAS");
        camera_valid = path_history_valid = false;
        return false;
    }
    // Lamp reports also refresh the placed-light cache. Keep that lookup in quiet runs.
    const auto describe_placed = [&](KnownLamp& lamp) {
        if (BbPtLog::Detailed()) {
            return PlacedText(lamp);
        }
        if (!lamp.mesh) {
            PlacedLight(lamp);
        }
        return std::string{};
    };
    // This frame's lamps in world space, without the player light and black lights. They
    // join the lamps seen earlier in this area, and all of those are traced.
    FrameData frame{};
    u32 count = 0;
    const bool new_area = options.cache_generation != known_generation;
    if (new_area) {
        known_generation = options.cache_generation;
        if (!known_lamps.empty() && life_lines < LifeLines) {
            ++life_lines;
            std::printf("RT lamps: life: a new area: the %zu lamps known are dropped\n",
                        known_lamps.size());
        }
        known_lamps.clear();
        fog_punches.clear();
        steady_spots.clear();
        sprite_bursts.Forget();
        sprite_lights.Forget();
    }
    sprite_lights.SetArea(options.fog.area);
    // The camera this frame's sprites are drawn from, for the sprite lights.
    {
        const auto to_view = Inverse(view.inv_view);
        std::copy_n(to_view.begin(), 12, sprite_camera.to_view.begin());
        sprite_camera.scale_x = view.proj[0];
        sprite_camera.scale_y = view.proj[1];
        sprite_camera.front = view.proj[3] > 0.0f ? -1.0f : 1.0f;
        sprite_camera.valid = true;
    }
    visible_lamps = 0;
    const bool markers = BbSettings::Get().rt_lamp_markers.load(std::memory_order_relaxed);
    if (options.lamps && !options.hide_lamps) {
        placed_lights.Pump();
        PumpItemSpots();
        // Placed lights are classified as fill lights by the effect spots of the map files.
        sprite_spots.Pump();
        if (fill_placed_version != placed_lights.Version() ||
            fill_spots_version != sprite_spots.Version()) {
            fill_placed_version = placed_lights.Version();
            fill_spots_version = sprite_spots.Version();
            fill_by_rule = placed_lights.Classify(
                [this](const std::array<float, 3>& at, float within) {
                    return sprite_spots.Near(at, within);
                });
            ++fill_version;
            std::printf("RT lamps: fill lights: %u of the %zu placed lights (not warm, or no "
                        "effect of the maps' files within %.1f m)\n",
                        fill_by_rule, placed_lights.Size(), RtPlacedLights::FixtureNear);
        }
        fill_out = options.remove_fill_lights && !markers;
        const auto& m = view.inv_view;
        // Slots stay put while lamps are added (the matches below hold pointers into them).
        known_lamps.reserve(MaxLights);
        const auto forget = [this](KnownLamp& known, const char* reason) {
            known.dropped_at = records;
            known.drop_reason = reason;
            known.gap_logged = false;
            ++life_dropped;
            known.colour = {};
            known.colour_avg = {};
            known.specular = {};
            known.family_b = false;
            known.family_a = false;
            known.draws_a = known.draws_b = 0;
            known.moving = false;
            known.last_seen = 0;
            known.fresh = true; // its glow slot starts over when reused
            known.unseen_on_screen = 0;
        };
        const auto distance = [](const std::array<float, 4>& a, const std::array<float, 4>& b) {
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        };
        // A lamp whose edit has "same brightness at any distance" (RtLampMarks::Edit::steady)
        // and whose light the game still lists is kept even when the game draws it dim or not
        // at all.
        const auto steady_edit = [this](KnownLamp& known) {
            const RtLampMarks::Edit* edit = LampEdit(known);
            return edit && edit->steady ? edit : nullptr;
        };
        const auto held = [&](KnownLamp& known) {
            return known.list_known && known.list_missing == 0 && steady_edit(known);
        };
        const std::array<float, 4> camera{m[3], m[7], m[11], 0.0f};
        for (size_t k = 0; k < 3; ++k) {
            BbSettings::Get().rt_camera_at[k] = camera[k]; // the menu's "Face me"
        }
        struct Drawn {
            const Light* light;
            std::array<float, 4> world; ///< world position, k
            KnownLamp* known = nullptr;
        };
        std::vector<Drawn> drawn;
        for (const Light& light : lights) {
            const auto& r = light.record;
            const auto& player = PlayerLight;
            const bool is_player = std::abs(r[4] - player[0]) < 1e-4f &&
                                   std::abs(r[5] - player[1]) < 1e-4f &&
                                   std::abs(r[6] - player[2]) < 1e-4f &&
                                   std::abs(r[3] - player[3]) < 1e-4f;
            if ((is_player && options.remove_player_light) ||
                std::max({r[4], r[5], r[6]}) <= 0.0f || r[3] <= 0.0f) {
                continue;
            }
            std::array<float, 4> world{};
            for (int row = 0; row < 3; ++row) {
                world[row] = m[row * 4] * r[0] + m[row * 4 + 1] * r[1] + m[row * 4 + 2] * r[2] +
                             m[row * 4 + 3];
            }
            world[3] = r[3];
            if (fill_out &&
                FillLightAt({world[0], world[1], world[2]},
                            {RtLampMarks::Hue({r[4], r[5], r[6]}), std::max({r[4], r[5], r[6]}),
                             1.0f / std::sqrt(r[3]), light.family_b},
                            r[3])) {
                ++fill_skipped;
                continue;
            }
            ++visible_lamps;
            // One lamp reaches several draws of a frame with different records (a flame's
            // flicker changes position, k and colour). Records within 30 cm are one lamp and
            // the first counts; otherwise the lamp would shine once per record.
            if (std::ranges::any_of(drawn, [&](const Drawn& d) {
                    return distance(d.world, world) < 0.3f;
                })) {
                --visible_lamps;
                continue;
            }
            drawn.push_back({&light, world});
        }
        // Metres from the camera to the edge of the lamp's reach; negative inside it.
        const auto beyond_reach_of = [&](const std::array<float, 4>& w) {
            return distance(w, camera) - 1.0f / std::sqrt(std::max(w[3], 1e-6f));
        };
        // A wide view can draw more lamps than the trace holds, so the ones whose light
        // reaches nearest the camera take the slots first.
        std::ranges::sort(drawn, {}, [&](const Drawn& d) { return beyond_reach_of(d.world); });
        drawn_lamps = u32(drawn.size());
        life_most_drawn = std::max(life_most_drawn, drawn_lamps);
        const auto update = [&](KnownLamp* same, const Drawn& d, bool new_lamp) {
            const auto& r = d.light->record;
            // A lamp that drifts from where it was first seen is carried, even when each step
            // stays within 30 cm.
            if (new_lamp) {
                same->anchor = {d.world[0], d.world[1], d.world[2], 0.0f};
                same->id = next_lamp_id++;
                same->first_seen = records;
                same->swayed = false;
            } else if (distance(same->anchor, d.world) > SwayedFromAnchor) {
                same->swayed = true;
            }
            if (!new_lamp && !same->moving &&
                distance(same->anchor, d.world) > MovedFromAnchor) {
                same->moving = true;
                if (carried_logged < 200) {
                    ++carried_logged;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lamps: lamp %zu moved %.2f m from where it was first seen, "
                                    "%.1f m from the camera: a carried light\n",
                                    size_t(same - known_lamps.data()), distance(same->anchor, d.world),
                                    distance(d.world, camera));
                    }
                }
            }
            const bool drawn_last_frame = same->last_seen + 1 == records;
            same->position_k = LampPosition(*same, d.world, drawn_last_frame);
            // A forgotten lamp drawn again restarts its average; averaged up from zero it would
            // shine dim for a second.
            const bool restart = new_lamp || same->colour == std::array<float, 3>{};
            same->colour = {r[4], r[5], r[6]};
            // A jump past a flame's flicker is the game fading or switching the lamp.
            const float now = *std::ranges::max_element(same->colour);
            const float usual = *std::ranges::max_element(same->colour_avg);
            if (restart || now < FlickerLeast * usual || now > FlickerMost * usual) {
                same->changed_at = records;
            }
            for (int c = 0; c < 3; ++c) {
                same->colour_avg[c] = restart ? same->colour[c]
                                               : same->colour_avg[c] +
                                                     0.125f * (same->colour[c] -
                                                               same->colour_avg[c]);
            }
            same->hue = RtLampMarks::Hue(same->colour_avg); // kept after a drop; an edit's key
            const float brightness = *std::ranges::max_element(same->colour);
            same->peak = restart ? brightness : std::max(same->peak, brightness);
            // Specular colour (record floats 8-10) and exponent scale (float 7, negated for a
            // family-B light shader), for path-traced highlights.
            same->family_b |= d.light->family_b;
            same->family_a |= d.light->draws_a > 0;
            same->draws_a += d.light->draws_a;
            same->draws_b += d.light->draws_b;
            same->specular = {r[8], r[9], r[10], same->family_b ? -r[7] : r[7]};
            if (!d.light->family_b) {
                list_specular_scale = r[7];
            }
            // A lamp lit from the game's list until now is not a new light; its bounce light
            // stays.
            same->list_free = false;
            if (same->listed) {
                same->listed = false;
                same->drawn_records = std::max({same->drawn_records, EffectSettled, EffectYoung});
                ++list_drawn;
            }
            same->previous_seen = same->last_seen;
            same->last_seen = records;
        };
        // With the area's fill lights off, those already in the table are forgotten. They
        // come back through the game's draws or its light list.
        if (fill_out) {
            for (auto& known : known_lamps) {
                if (known.colour != std::array<float, 3>{} &&
                    FillLight(known, LampEdit(known))) {
                    forget(known, "a fill light, and the area's fill lights are off");
                    known.listed = false;
                    known.list_free = true;
                    ++fill_removed;
                }
            }
        }
        // A drawn lamp is the nearest known one within 30 cm. The radius is not compared: a
        // flame flickers its radius too, and a second copy of a lamp would double its light.
        // All of these are matched first, so a carried light below cannot take a lamp drawn in
        // its place this frame.
        for (auto& d : drawn) {
            float best = 0.3f;
            for (auto& known : known_lamps) {
                if (const float dist = distance(known.position_k, d.world);
                    !known.mesh && dist < best) {
                    best = dist;
                    d.known = &known;
                }
            }
            if (d.known) {
                update(d.known, d, false);
            }
        }
        // Marked point lights (docs/RT_SHADOWS.md, "Point lights"): the merged copies of the
        // meshes marked Point light in the scene. One near a live, uncarried game lamp in the
        // table is left to that lamp. The rest keep their lamp (the nearest marked one within
        // 30 cm) and count as drawn this record. This happens before the game's new lamps take
        // slots, so they give way only to a lamp DrawnLampSlack nearer, as the game's drawn
        // lamps do.
        MergePointLights(options.point_lights);
        // Sprite lights (docs/RT_SHADOWS.md, "Sprite lights"): one lamp per fire of a light
        // source texture, at the fire's centre, with the mark's colour and intensity scaled by
        // the fire's fade, flicker and size. Settled game lamps near the fire are dimmed by the
        // sprite light's share once it has a slot, so the two never add up.
        sprite_lamps.clear();
        {
            const std::vector<RtSpriteMarks::Light>& marks = sprite_marks.Lights();
            std::array<u32, RtSpriteMarks::MostLights> lit{}, replacing{};
            std::array<float, RtSpriteMarks::MostLights> smallest{}, largest{};
            constexpr bool volume = RtTuning::SpriteLightVolume;
            const float flicker_strength =
                BbSettings::Get().rt_fire_flicker.load(std::memory_order_relaxed)
                    ? RtTuning::FireFlicker
                    : 0.0f;
            u32 followed = 0, of_marked = 0, kept = 0, steady = 0, moving = 0, partly = 0;
            u32 ahead = 0;
            // Use map spots for fires the game has yet to draw.
            if (!marks.empty() && RtTuning::SpriteLightUnseen) {
                sprite_spots.Update(
                    sprite_lights, {camera[0], camera[1], camera[2]},
                    [&](u64 key, const RtSpriteLights::Point& at) {
                        return sprite_marks.LightFor(key, options.fog.area, at) != nullptr;
                    },
                    {.keep_dark = RtTuning::SpriteLightKeepDark,
                     .strict = RtTuning::SpriteLightStrict});
            } else {
                sprite_lights.DropPlaced();
            }
            for (RtSpriteLights::Source& source : sprite_lights.Sources()) {
                ++followed;
                ahead += source.placed && !source.seen;
                const bool held = source.steady || source.fixed_candle;
                steady += held;
                moving += source.moving;
                partly += source.drawn && !source.whole;
                const RtSpriteMarks::Light* mark =
                    sprite_marks.LightFor(source.texture.key, options.fog.area, source.at);
                if (!mark) {
                    continue;
                }
                ++of_marked;
                kept += !source.drawn && held;
                const size_t mark_index = size_t(mark - marks.data());
                const std::array<float, 4> at{source.at[0], source.at[1], source.at[2], 0.0f};
                float game_lamp = std::numeric_limits<float>::max();
                KnownLamp* const own_lamp = SpriteLightsLamp(source.low, source.high, &game_lamp);
                const bool replaces = own_lamp != nullptr;
                const RtLampMarks::Edit* const edit = own_lamp ? LampEdit(*own_lamp) : nullptr;
                // The lamp slider can independently scale a replacement sprite's intensity.
                const float intensity =
                    edit ? edit->SpriteIntensity(mark->intensity) : mark->intensity;
                // The mark's colour, or the colour of the lamp it replaces when that lamp's
                // edit keeps it (RtLampMarks::Edit::keep_colour).
                std::array<float, 3> hue = mark->colour;
                bool lamps_colour = false;
                if (edit && edit->keep_colour) {
                    const auto& c = own_lamp->colour_avg;
                    const auto kept = RtLampMarks::Hue(
                        {c[0] * edit->tint[0], c[1] * edit->tint[1], c[2] * edit->tint[2]});
                    if (kept != std::array<float, 3>{}) {
                        hue = kept;
                        lamps_colour = true;
                    }
                }
                const bool shines = source.fade > 0.0f && intensity > 0.0f;
                // Combine sprite flicker with brightness changes in the lamp it replaces.
                float game_flicker = 1.0f;
                float flicker = 1.0f;
                if (!source.fixed_candle) {
                    if (own_lamp && own_lamp->last_seen == records &&
                        records - own_lamp->changed_at > FlickerSteadies) {
                        const auto& c = own_lamp->colour;
                        const auto& avg = own_lamp->colour_avg;
                        const float now = std::max({c[0], c[1], c[2]});
                        const float usual = std::max({avg[0], avg[1], avg[2]});
                        if (usual > 1e-4f) {
                            game_flicker = std::clamp(now / usual, RtSpriteLights::FlickerLow,
                                                      RtSpriteLights::FlickerHigh);
                        }
                    }
                    flicker = std::clamp(
                        1.0f + flicker_strength * (source.flicker * game_flicker - 1.0f),
                        0.1f, 3.0f);
                }
                if (shines && source.drawn) {
                    sprite_light_dimmest = std::min(sprite_light_dimmest, flicker);
                    sprite_light_brightest = std::max(sprite_light_brightest, flicker);
                    sprite_light_own_low = std::min(sprite_light_own_low, source.flicker);
                    sprite_light_game_low = std::min(sprite_light_game_low, game_flicker);
                }
                lit[mark_index] += shines;
                replacing[mark_index] += shines && replaces;
                if (shines && source.size > 0.0f) {
                    smallest[mark_index] = smallest[mark_index] > 0.0f
                                               ? std::min(smallest[mark_index], source.size)
                                               : source.size;
                    largest[mark_index] = std::max(largest[mark_index], source.size);
                }
                // Fixed candles keep the mark's brightness and reach when their flames shrink.
                const float grow =
                    source.fixed_candle ? 1.0f : SpriteLightGrow(source.size, mark->size);
                if (!source.told && source.age >= 0.25f && sprite_light_lines < 400) {
                    source.told = true;
                    ++sprite_light_lines;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT sprite lights: source %u of texture %016llx at (%.2f %.2f "
                                    "%.2f) in area %u, %.1f m from the camera: %u sprites, %.4f m2 in "
                                    "all, its flames %.2f m across and %.2f m tall, size %.2f m; "
                                    "its mark: %s, intensity %.2f with lamp multiplier x%.2f, "
                                    "reach %.1f m, for a fire of %.2f "
                                    "m: x%.2f for this one; the game's nearest settled lamp %s from "
                                    "its sprites: %s; colour %.2f %.2f %.2f (%s)\n",
                                    source.id, static_cast<unsigned long long>(source.texture.key),
                                    source.at[0], source.at[1], source.at[2], options.fog.area,
                                    distance(at, camera), source.sprites, source.area, source.width,
                                    source.height, source.size,
                                    mark->place ? "this place's" : "the texture's", mark->intensity,
                                    edit && edit->keep_intensity ? edit->intensity : 1.0f,
                                    mark->reach, mark->size, grow,
                                    game_lamp < 1e6f ? fmt::format("{:.2f} m away", game_lamp).c_str()
                                                     : "not known here",
                                    replaces ? "the sprite light shines in its place"
                                             : "the sprite light is the fire's only one",
                                    hue[0], hue[1], hue[2],
                                    lamps_colour ? "that lamp's, kept by its edit" : "its mark's");
                    }
                }
                if (!shines) {
                    continue;
                }
                MeshLamp lamp;
                lamp.sprite = true;
                lamp.fixed_candle = source.fixed_candle;
                lamp.sprite_id = source.id;
                lamp.box_low = source.low;
                lamp.box_high = source.high;
                lamp.share = source.fade;
                // With RtTuning::LampNatural the mark's reach is not used; the fire's size alone
                // sets how far its light carries.
                const float reach =
                    std::clamp((RtTuning::LampNatural ? SpriteNaturalRadius : mark->reach) *
                                   std::sqrt(grow),
                               0.5f, RtSpriteMarks::MaxReach);
                lamp.world = {source.at[0], source.at[1], source.at[2], 1.0f / (reach * reach)};
                const float shine = CandleBrightness * intensity * grow * source.fade * flicker;
                // Emit from the fire's volume: an upright ellipsoid (rt_bounce.comp, LampBall).
                if (volume) {
                    const float across = std::clamp(0.5f * source.width, 0.01f, 3.0f);
                    lamp.shape = {0.0f,   0.0f, 0.0f, 0.0f,
                                  across, std::clamp(0.5f * source.height, 0.01f, 4.0f), across, 1.0f,
                                  0.0f,   0.0f, 0.0f, 0.0f};
                }
                lamp.colour = {shine * hue[0], shine * hue[1], shine * hue[2]};
                lamp.members = source.sprites;
                lamp.entry = u32(mark_index);
                sprite_lamps.push_back(lamp);
            }
            auto& shared = BbSettings::Get();
            for (size_t i = 0; i < marks.size() && i < lit.size(); ++i) {
                shared.rt_sprite_light_lit[i] = int(lit[i]);
                shared.rt_sprite_light_replacing[i] = int(replacing[i]);
                shared.rt_sprite_light_smallest[i] = smallest[i];
                shared.rt_sprite_light_largest[i] = largest[i];
                // Drawn recently in a layout that cannot be read.
                const auto unread = std::ranges::find(sprite_light_unread, marks[i].key,
                                                      [](const auto& u) { return u.first; });
                shared.rt_sprite_light_unread[i] =
                    unread != sprite_light_unread.end() && frame_index - unread->second < 120;
            }
            if (records >= sprite_light_next_report && (of_marked || !marks.empty())) {
                sprite_light_next_report = records + 600;
                const RtSpriteLights::Counts counts = sprite_lights.TakeCounts();
                const RtSpriteSpots::Counts spots = sprite_spots.TakeCounts();
                u32 unread_now = 0;
                for (const auto& unread : sprite_light_unread) {
                    unread_now += frame_index - unread.second < 120;
                }
                if (BbPtLog::Detailed()) {
                    std::printf("RT sprite lights: %zu marks; %u sources followed (%u steady, %u "
                                "carried), %u of them under a mark: %zu with a lamp, %u kept lit "
                                "out of the view, %u drawn in part; since the last report %u "
                                "started, %u faded when the game stopped drawing them, %u put out "
                                "with their spot in view, %u sprites left out (the list full), %u "
                                "frames a fire wholly in view showed far fewer sprites than "
                                "usual; %u marked textures drawn in a way not read; the drawn "
                                "ones' light went from x%.2f to x%.2f of its average (flicker "
                                "x%.2f; lowest from the sprites x%.2f, from the game's lamp "
                                "x%.2f); ahead of their sprites: %u lit now, from %u spots of the "
                                "%u loaded maps' files, %u kinds of spot learned (%u trusted); "
                                "since the last report %u placed, %u spots confirmed by a drawn "
                                "fire, %u found dark; %u spots here kept dark by their saved "
                                "verdicts\n",
                                marks.size(), followed, steady, moving, of_marked, sprite_lamps.size(),
                                kept, partly, counts.started, counts.faded, counts.put_out,
                                counts.no_room, counts.thin, unread_now, sprite_light_dimmest,
                                sprite_light_brightest, flicker_strength, sprite_light_own_low,
                                sprite_light_game_low, ahead, spots.spots, spots.maps, spots.fires,
                                spots.trusted, spots.placed, spots.confirmed, spots.dark,
                                spots.kept_dark);
                }
                sprite_light_dimmest = sprite_light_brightest = 1.0f;
                sprite_light_own_low = sprite_light_game_low = 1.0f;
            }
        }
        // Without the sprite lights the game's own lamps shine in their place.
        if (!RtTuning::SpriteLights) {
            sprite_lamps.clear();
        }
        struct MeshDrawn {
            const MeshLamp* lamp;
            KnownLamp* known = nullptr;
        };
        std::vector<MeshDrawn> mesh_drawn;
        mesh_left_to_game = 0;
        for (const auto& lamp : sprite_lamps) {
            mesh_drawn.push_back({&lamp});
        }
        for (const auto& lamp : mesh_lamps) {
            // A hand-placed light stays even beside a game lamp: it was positioned by eye.
            if (!lamp.user_placed && std::ranges::any_of(known_lamps, [&](const KnownLamp& k) {
                    return !k.mesh && !k.moving && k.colour != std::array<float, 3>{} &&
                           distance(k.position_k, lamp.world) < MeshLightNearGame;
                })) {
                ++mesh_left_to_game;
                continue;
            }
            mesh_drawn.push_back({&lamp});
        }
        std::ranges::sort(mesh_drawn, {},
                          [&](const MeshDrawn& d) { return beyond_reach_of(d.lamp->world); });
        const auto update_mesh = [&](KnownLamp* same, const MeshLamp& lamp, bool new_lamp) {
            if (new_lamp) {
                same->anchor = {lamp.world[0], lamp.world[1], lamp.world[2], 0.0f};
                same->id = next_lamp_id++;
                same->first_seen = records;
            }
            same->mesh = true;
            same->sprite = lamp.sprite;
            same->fixed_candle = lamp.fixed_candle;
            same->sprite_id = lamp.sprite_id;
            same->user_placed = lamp.user_placed;
            same->placed_id = lamp.placed_id;
            same->distant = lamp.distant;
            same->key = lamp.key;
            same->shape = lamp.shape;
            same->members = lamp.members;
            same->mesh_entry = lamp.entry;
            same->position_k = lamp.world;
            same->colour = lamp.colour;
            same->colour_avg = lamp.colour; // no flicker
            same->specular = {lamp.colour[0], lamp.colour[1], lamp.colour[2], 1000.0f};
            same->last_seen = records;
        };
        for (auto& d : mesh_drawn) {
            float best = 0.3f;
            for (auto& known : known_lamps) {
                if (!known.mesh || known.user_placed != d.lamp->user_placed ||
                    known.sprite != d.lamp->sprite || known.last_seen == records) {
                    continue;
                }
                // A hand-placed light is matched by its id, wherever the menu's offset moves it.
                // A sprite light is matched by its source's id, wherever its fire is carried,
                // and a marked one by its position.
                if (d.lamp->user_placed) {
                    if (known.placed_id == d.lamp->placed_id) {
                        d.known = &known;
                        break;
                    }
                } else if (d.lamp->sprite) {
                    if (known.sprite_id == d.lamp->sprite_id) {
                        d.known = &known;
                        break;
                    }
                } else if (const float dist = distance(known.position_k, d.lamp->world);
                           dist < best) {
                    best = dist;
                    d.known = &known;
                }
            }
            if (d.known) {
                update_mesh(d.known, *d.lamp, false);
            }
        }
        // A slot for a new lamp at `world` (position, k), or null when the lamp is left out. A
        // free slot comes first, then a forgotten lamp's. Otherwise the lamp farthest outside
        // its reach from the camera gives up its slot, and only to a nearer lamp. Evicting by
        // age would light a spot by the view direction, and evicting unconditionally lets far
        // lamps take each other's slots without end.
        // A lamp the game drew this frame gives way too, to one DrawnLampSlack nearer, so
        // distant lanterns drawn every frame cannot keep nearer lamps out. The drawn lamps come
        // nearest first, so this frame's new lamps do not take each other's slots.
        // Key lights (docs/RT_SHADOWS.md, "Lights per area, long distance lights") are outside
        // that contest: far from the camera by design, they would lose to every nearer lamp.
        // One shining this record never gives up its slot, and a new one (`key`) takes the slot
        // the rule picks whatever its own distance.
        const auto take_slot = [&](const std::array<float, 4>& world,
                                   bool key = false) -> KnownLamp* {
            if (known_lamps.size() < MaxLights) {
                return &known_lamps.emplace_back();
            }
            KnownLamp* same = nullptr;
            float worst = 0.0f;
            bool forgotten = false;
            for (auto& known : known_lamps) {
                if (known.mesh && known.key && known.last_seen == records) {
                    continue;
                }
                const bool dead = known.colour == std::array<float, 3>{};
                const float beyond = beyond_reach_of(known.position_k) -
                                     (known.last_seen == records ? DrawnLampSlack : 0.0f);
                if (!same || (dead && !forgotten) || (dead == forgotten && beyond > worst)) {
                    same = &known;
                    worst = beyond;
                    forgotten = dead;
                }
            }
            const float beyond_new = beyond_reach_of(world);
            if (!same || (!forgotten && !key && worst <= beyond_new)) {
                ++life_untraced;
                return nullptr;
            }
            if (!forgotten) {
                const bool drawn_now = same->last_seen == records;
                ++life_evicted;
                life_evicted_drawn += drawn_now;
                if (lamps_evicted_logged < 100) {
                    ++lamps_evicted_logged;
                    const float beyond = beyond_reach_of(same->position_k);
                    std::printf("RT lamps: table full: lamp %zu (id %u%s) at (%.2f %.2f %.2f), "
                                "%.1f m beyond its reach%s, gives its slot to a new lamp at "
                                "(%.2f %.2f %.2f), %.1f m beyond its reach%s\n",
                                size_t(same - known_lamps.data()), same->id,
                                same->sprite ? ", a sprite light"
                                : same->mesh ? ", a marked point light"
                                             : "",
                                same->position_k[0],
                                same->position_k[1], same->position_k[2], beyond,
                                drawn_now ? " (drawn this frame)" : "", world[0], world[1],
                                world[2], beyond_new, beyond < 0.0f ? " (within reach)" : "");
                }
            }
            *same = {};
            return same;
        };
        // The key lights without a lamp yet take their slots first.
        for (auto& d : mesh_drawn) {
            if (d.known || !d.lamp->key) {
                continue;
            }
            if (KnownLamp* same = take_slot(d.lamp->world, true)) {
                d.known = same;
                update_mesh(same, *d.lamp, true);
            }
        }
        // The rest: a carried light that moved (KnownLamp::moving), else a new lamp.
        const auto tint = [](const std::array<float, 3>& c) {
            const float peak = std::max({c[0], c[1], c[2], 1e-6f});
            return std::array<float, 3>{c[0] / peak, c[1] / peak, c[2] / peak};
        };
        for (auto& d : drawn) {
            if (d.known) {
                continue;
            }
            const auto& r = d.light->record;
            const auto drawn_tint = tint({r[4], r[5], r[6]});
            KnownLamp* carried = nullptr;
            KnownLamp* nearest = nullptr; // seen lately, for the log
            float carried_dist = 0.0f, nearest_dist = 3.0f;
            for (auto& known : known_lamps) {
                const u64 gap = records - known.last_seen;
                if (known.mesh || gap == 0 || gap > CarriedRecords ||
                    known.colour == std::array<float, 3>{}) {
                    continue;
                }
                const float dist = distance(known.position_k, d.world);
                if (dist < nearest_dist) {
                    nearest_dist = dist;
                    nearest = &known;
                }
                const auto known_tint = tint(known.colour_avg);
                bool same_tint = true;
                for (int c = 0; c < 3; ++c) {
                    same_tint &= std::abs(known_tint[c] - drawn_tint[c]) < 0.2f;
                }
                // An effect's light (a bullet's) moves farther in a frame than a carried torch.
                const float step = PlacedLight(known) ? CarriedStep : CarriedStepEffect;
                if (same_tint && dist < step + CarriedStepPerRecord * float(gap - 1) &&
                    (!carried || dist < carried_dist)) {
                    carried = &known;
                    carried_dist = dist;
                }
            }
            if (carried) {
                const u64 gap = records - carried->last_seen;
                ++carried_steps;
                carried_largest = std::max(carried_largest, carried_dist);
                if (!carried->moving || gap > 1) {
                    carried_gaps += gap > 1;
                    if (carried_logged < 200) {
                        ++carried_logged;
                        if (BbPtLog::Detailed()) {
                            std::printf("RT lamps: lamp %zu followed %.2f m%s, %.1f m from the "
                                        "camera (radius %.1f m)%s\n",
                                        size_t(carried - known_lamps.data()), carried_dist,
                                        gap > 1 ? (" after " + std::to_string(gap) +
                                                   " records not drawn").c_str()
                                                : "",
                                        distance(d.world, camera), 1.0f / std::sqrt(d.world[3]),
                                        carried->moving ? "" : ": a carried light");
                        }
                    }
                }
                carried->moving = true;
                d.known = carried;
                update(carried, d, false);
                continue;
            }
            if (nearest && carried_logged < 200) {
                ++carried_logged;
                ++carried_near_new;
                if (BbPtLog::Detailed()) {
                    std::printf("RT lamps: new lamp at (%.2f %.2f %.2f) %.2f m from lamp %zu (seen %llu "
                                "records ago, tint %.2f %.2f %.2f vs %.2f %.2f %.2f): not followed\n",
                                d.world[0], d.world[1], d.world[2], nearest_dist,
                                size_t(nearest - known_lamps.data()),
                                (unsigned long long)(records - nearest->last_seen), drawn_tint[0],
                                drawn_tint[1], drawn_tint[2], tint(nearest->colour_avg)[0],
                                tint(nearest->colour_avg)[1], tint(nearest->colour_avg)[2]);
                }
            }
            KnownLamp* same = take_slot(d.world);
            if (!same) {
                continue;
            }
            d.known = same;
            update(same, d, true);
        }
        // The marked point lights without a lamp take slots by the same rule.
        for (auto& d : mesh_drawn) {
            if (d.known) {
                continue;
            }
            KnownLamp* same = take_slot(d.lamp->world);
            if (!same) {
                continue;
            }
            d.known = same;
            update_mesh(same, *d.lamp, true);
        }
        // The game's own light list: a lamp whose light object is gone is forgotten, and the
        // lights the game has not drawn yet shine from the list.
        if (game_lights.Read({camera[0], camera[1], camera[2]})) {
            const bool unseen_on = RtTuning::LampUnseen;
            std::erase_if(list_refused, [&](u64 address) {
                return std::ranges::find(game_lights.Lights(), address,
                                         &RtGameLights::Light::address) ==
                       game_lights.Lights().end();
            });
            const auto peak = [](const std::array<float, 3>& c) {
                return std::max({c[0], c[1], c[2]});
            };
            for (auto& known : known_lamps) {
                if (known.mesh) {
                    continue;
                }
                const auto& w = known.position_k;
                const RtGameLights::Light* light = game_lights.Near({w[0], w[1], w[2]});
                if (light) {
                    known.list_known = true;
                    known.list_missing = 0;
                    known.list_pulse = std::clamp(light->pulse, 0.01f, 1.0f);
                } else if (known.list_known) {
                    ++known.list_missing;
                }
                if (known.colour == std::array<float, 3>{}) {
                    continue;
                }
                if (known.listed) {
                    const float beyond = beyond_reach_of(known.position_k);
                    const RtLampMarks::Edit* steady = steady_edit(known);
                    if (!light || !unseen_on || !light->still || beyond > ListFar ||
                        (peak(light->colour) <= 0.0f && !steady)) {
                        forget(known, !unseen_on  ? "lamps the game has not drawn are off"
                                      : !light    ? "the game took its light away"
                                      : beyond > ListFar ? "not drawn by the game, now far away"
                                                         : "not drawn by the game, it moved or "
                                                           "went out");
                        known.listed = false;
                        known.list_free = true;
                        continue;
                    }
                    known.position_k[3] = 1.0f / (light->radius * light->radius);
                    if (steady) {
                        const auto lit = ListSteady(*light, steady->look.brightness);
                        known.colour = known.colour_avg = lit.colour;
                        known.specular = {lit.specular[0], lit.specular[1], lit.specular[2],
                                          list_specular_scale};
                    } else {
                        known.colour = known.colour_avg = light->colour;
                        known.specular = {light->specular[0], light->specular[1],
                                          light->specular[2], list_specular_scale};
                    }
                } else if (light && known.last_seen == records && peak(light->colour) > 1e-4f) {
                    // Drawn now: the game's record against the list's values, for the log.
                    const size_t kind = PlacedLight(known) ? 0 : 1;
                    const auto note = [](ListRatio& ratio, float value) {
                        ratio.least = std::min(ratio.least, value);
                        ratio.most = std::max(ratio.most, value);
                        ratio.sum += value;
                        ++ratio.count;
                    };
                    note(list_colour[kind], peak(known.colour) / peak(light->colour));
                    if (peak(light->specular) > 1e-4f) {
                        note(list_highlight[kind],
                             std::max({known.specular[0], known.specular[1],
                                       known.specular[2]}) /
                                 peak(light->specular));
                    }
                } else if (!light && known.list_known && !known.moving &&
                           known.last_seen != records && known.list_missing >= ListGone) {
                    ++list_gone;
                    forget(known, "the game took its light away");
                }
            }
            for (const RtGameLights::Light& light : game_lights.Lights()) {
                if (!unseen_on || light.age < ListSettled || !light.still ||
                    std::ranges::find(list_refused, light.address) != list_refused.end()) {
                    continue;
                }
                // A light that is dark in the list shines only when a steady edit matches it.
                const int alike =
                    lamp_marks.AnyAlike()
                        ? lamp_marks.FindAlike({light.hue, peak(light.colour), light.radius, false})
                        : -1;
                const RtLampMarks::Edit* steady =
                    alike >= 0 && lamp_marks.At(alike).steady ? &lamp_marks.At(alike) : nullptr;
                if (peak(light.colour) <= 0.0f && !steady) {
                    continue;
                }
                const std::array<float, 4> world{light.position[0], light.position[1],
                                                 light.position[2],
                                                 1.0f / (light.radius * light.radius)};
                if (fill_out && FillLightAt(light.position,
                                            {light.hue, peak(light.colour), light.radius, false},
                                            world[3])) {
                    continue;
                }
                const auto& player = PlayerLight;
                const bool is_player = std::abs(light.colour[0] - player[0]) < 1e-3f &&
                                       std::abs(light.colour[1] - player[1]) < 1e-3f &&
                                       std::abs(light.colour[2] - player[2]) < 1e-3f &&
                                       std::abs(world[3] - player[3]) < 1e-3f;
                // Skips the player's own light, a light too far away and one drawn this record.
                // A spot that already has a lamp, lit or dropped by the game's draws, is
                // skipped below.
                if (is_player || beyond_reach_of(world) > ListNear ||
                    std::ranges::any_of(drawn, [&](const Drawn& d) {
                        return distance(d.world, world) < 0.3f;
                    })) {
                    continue;
                }
                KnownLamp* same = nullptr;
                bool taken = false;
                for (auto& known : known_lamps) {
                    if (known.mesh || distance(known.position_k, world) >= 0.3f) {
                        continue;
                    }
                    // A dropped lamp's slot is taken again where the drop was not the game's
                    // doing, or for a light a steady edit keeps lit.
                    if (known.colour == std::array<float, 3>{} && (known.list_free || steady) &&
                        !same) {
                        same = &known;
                    } else {
                        taken = true;
                    }
                }
                if (taken) {
                    continue;
                }
                if (same) {
                    *same = {};
                } else if (same = take_slot(world); !same) {
                    --life_untraced; // counts the game's draws left out, not these
                    continue;
                }
                same->position_k = world;
                same->anchor = {world[0], world[1], world[2], 0.0f};
                same->game_position = light.position;
                same->id = next_lamp_id++;
                same->first_seen = records;
                if (steady) {
                    const auto lit = ListSteady(light, steady->look.brightness);
                    same->colour = same->colour_avg = lit.colour;
                    same->specular = {lit.specular[0], lit.specular[1], lit.specular[2],
                                      list_specular_scale};
                } else {
                    same->colour = same->colour_avg = light.colour;
                    same->specular = {light.specular[0], light.specular[1], light.specular[2],
                                      list_specular_scale};
                }
                same->peak = peak(same->colour);
                same->hue = RtLampMarks::Hue(same->colour_avg);
                same->listed = true;
                same->list_known = true;
                same->list_address = light.address;
                ++list_made;
                if (life_lines < LifeLines) {
                    ++life_lines;
                    const auto placed_text = describe_placed(*same);
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lamps: life: lamp %zu (id %u) lit from the game's light "
                                    "list, not drawn yet: at (%.2f %.2f %.2f) radius %.1f m colour "
                                    "(%.2f %.2f %.2f), %.1f m from the camera; %s\n",
                                    size_t(same - known_lamps.data()), same->id, world[0], world[1],
                                    world[2], light.radius, light.colour[0], light.colour[1],
                                    light.colour[2], distance(world, camera),
                                    placed_text.c_str());
                    }
                }
            }
        }
        // Game lamps replaced this record: settled lamps near a sprite light that has a slot.
        for (auto& known : known_lamps) {
            known.replaced = 0.0f;
        }
        for (const auto& d : mesh_drawn) {
            if (!d.known || !d.lamp->sprite) {
                continue;
            }
            for (auto& known : known_lamps) {
                if (known.mesh || known.colour == std::array<float, 3>{} ||
                    (known.drawn_records < EffectSettled && !known.listed &&
                     !PlacedLight(known))) {
                    continue;
                }
                const auto& low = d.lamp->box_low;
                const auto& high = d.lamp->box_high;
                const float away = BoxDistance(low, high, known.position_k.data());
                if (SpriteReplaces(known, low, high, away)) {
                    known.replaced = std::max(known.replaced, d.lamp->share);
                } else if (known.swayed && away < HeldReplace && !known.held_told &&
                           held_lines < 32) {
                    known.held_told = true;
                    ++held_lines;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lamps: lamp %zu (id %u) at (%.2f %.2f %.2f), radius %.1f m, "
                                    "is held: it keeps its light %.2f m from sprite light %u, a fire "
                                    "%.2f m across\n",
                                    size_t(&known - known_lamps.data()), known.id,
                                    known.position_k[0], known.position_k[1], known.position_k[2],
                                    1.0f / std::sqrt(std::max(known.position_k[3], 1e-6f)), away,
                                    d.lamp->sprite_id,
                                    std::max({high[0] - low[0], high[1] - low[1], high[2] - low[2]}));
                    }
                }
            }
        }
        // A marked lamp whose meshes left the scene (evicted, gone, unmarked, or a game lamp
        // came near them) is forgotten. It comes back like a dropped lamp when they return.
        for (auto& known : known_lamps) {
            if (known.mesh && known.last_seen != records &&
                known.colour != std::array<float, 3>{}) {
                forget(known, known.sprite
                                  ? "its sprites are gone (the fire went out or left, or its "
                                    "mark was taken away)"
                                  : "its marked meshes are gone (out of the cache, unmarked, or a "
                                    "game light by them)");
            }
        }
        // A moving lamp the game stopped drawing is gone (its holder left, or put it away):
        // it fades out where it was last seen instead of staying there.
        for (auto& known : known_lamps) {
            if (known.moving && known.last_seen != 0 && records - known.last_seen >= CarriedUnseen) {
                ++carried_faded;
                forget(known, "a carried light the game stopped drawing");
            }
        }
        if (records >= carried_next_report && (carried_steps || carried_near_new)) {
            carried_next_report = records + 600;
            u32 moving = 0;
            for (const auto& known : known_lamps) {
                moving += known.moving;
            }
            if (BbPtLog::Detailed()) {
                std::printf("RT lamps: carried: %u moving now; %u steps followed (largest %.2f m, %u "
                            "after records not drawn), %u faded out, %u new lamps near a recent one\n",
                            moving, carried_steps, carried_largest, carried_gaps, carried_faded,
                            carried_near_new);
            }
            carried_steps = carried_gaps = carried_faded = carried_near_new = 0;
            carried_largest = 0.0f;
        }
        // A kept lamp the game no longer draws while its spot is in plain view no longer
        // exists. A moving light (the player's own, a carried lantern) would otherwise leave a
        // copy of itself wherever its holder stood, while a world lamp is drawn whenever its
        // position is in the frustum. 30 frames of grace forgive draw-list hiccups, the 25 m
        // bound keeps draw-distance culling of real lamps out of it, and frames that draw no
        // lamps at all (loads, menus) prove nothing and are skipped.
        if (visible_lamps > 0) {
            const auto to_view = Inverse(m);
            const auto& pr = view.proj;
            for (auto& known : known_lamps) {
                const auto& w = known.position_k;
                const bool dead = known.colour == std::array<float, 3>{};
                // A moving lamp fades out by time instead (above).
                // A lamp of the game's list not drawn yet has its own rule (the life log).
                if (known.last_seen == records || dead || known.moving || known.listed ||
                    held(known)) {
                    known.unseen_on_screen = 0;
                    continue;
                }
                // A light the map's light files place here is no copy of a moving one. The game
                // switches some of them off as the player moves, a few metres away and in plain
                // view, likely to keep its unshadowed lights from shining through walls. Path
                // tracing shadows them, so it keeps them lit (at their average colour).
                if (BbSettings::Get().rt_keep_placed_lights.load(std::memory_order_relaxed) &&
                    PlacedLight(known)) {
                    if (known.unseen_on_screen++ == 30 && life_lines < LifeLines) {
                        ++life_lines;
                        const auto placed_text = describe_placed(known);
                        if (BbPtLog::Detailed()) {
                            std::printf("RT lamps: life: lamp %zu (id %u) kept: the game stopped "
                                        "drawing it on screen, a placed light; %s\n",
                                        size_t(&known - known_lamps.data()), known.id,
                                        placed_text.c_str());
                        }
                    }
                    continue;
                }
                const float vx = to_view[0] * w[0] + to_view[1] * w[1] + to_view[2] * w[2] +
                                 to_view[3];
                const float vy = to_view[4] * w[0] + to_view[5] * w[1] + to_view[6] * w[2] +
                                 to_view[7];
                const float vz = to_view[8] * w[0] + to_view[9] * w[1] + to_view[10] * w[2] +
                                 to_view[11];
                bool on_screen = vz * -pr[3] > 0.0f && // in front (ViewFromDepth's sign)
                                 vx * vx + vy * vy + vz * vz < 25.0f * 25.0f;
                if (on_screen) {
                    const float nx = vx * pr[0] / vz, ny = vy * pr[1] / vz;
                    on_screen = std::abs(nx) < 0.85f && std::abs(ny) < 0.85f;
                }
                if (!on_screen) {
                    known.unseen_on_screen = 0;
                } else if (++known.unseen_on_screen >= 30) {
                    const size_t slot = size_t(&known - known_lamps.data());
                    const auto placed_text = describe_placed(known);
                    if (BbPtLog::Detailed()) {
                        std::printf("RT bounce: lamp at (%.2f %.2f %.2f) colour (%.2f %.2f %.2f) "
                                    "dropped: on screen but no longer drawn (a moved or carried "
                                    "light); lamp %zu (id %u), %.1f m from the camera, radius %.1f "
                                    "m, drawn %llu frames since it was first seen %llu frames ago, "
                                    "the last %llu frames ago; %s\n",
                                    w[0], w[1], w[2], known.colour[0], known.colour[1],
                                    known.colour[2], slot, known.id,
                                    std::sqrt(vx * vx + vy * vy + vz * vz),
                                    1.0f / std::sqrt(std::max(w[3], 1e-6f)),
                                    (unsigned long long)known.drawn_records,
                                    (unsigned long long)(records - known.first_seen),
                                    (unsigned long long)(records - known.last_seen),
                                    placed_text.c_str());
                    }
                    forget(known, "on screen but no longer drawn");
                }
            }
        }
        // Where a lamp is in this frame's view: its distance, whether its centre is on screen,
        // and whether its light's sphere crosses the view (tested against the side planes; the
        // game draws a lamp whose light can reach the picture).
        struct Look {
            float distance = 0.0f;
            bool front = false, centre = false, sphere = false;
            float u = -1.0f, v = -1.0f;
        };
        const auto to_view = Inverse(m);
        const auto look = [&](const std::array<float, 4>& w) {
            const auto& pr = view.proj;
            const float vx = to_view[0] * w[0] + to_view[1] * w[1] + to_view[2] * w[2] +
                             to_view[3];
            const float vy = to_view[4] * w[0] + to_view[5] * w[1] + to_view[6] * w[2] +
                             to_view[7];
            const float vz = to_view[8] * w[0] + to_view[9] * w[1] + to_view[10] * w[2] +
                             to_view[11];
            Look out;
            out.distance = std::sqrt(vx * vx + vy * vy + vz * vz);
            const float depth = pr[3] > 0.0f ? -vz : vz; // positive in front (ViewFromDepth)
            const float sx = std::abs(pr[0]), sy = std::abs(pr[1]);
            const float radius = 1.0f / std::sqrt(std::max(w[3], 1e-6f));
            out.front = depth > 0.0f;
            out.sphere = depth > -radius &&
                         std::abs(vx) * sx - depth <= radius * std::sqrt(sx * sx + 1.0f) &&
                         std::abs(vy) * sy - depth <= radius * std::sqrt(sy * sy + 1.0f);
            if (out.front) {
                const float nx = vx * pr[0] / vz, ny = vy * pr[1] / vz;
                out.centre = std::abs(nx) <= 1.0f && std::abs(ny) <= 1.0f;
                out.u = 0.5f + 0.5f * nx;
                out.v = 0.5f - 0.5f * ny;
            }
            return out;
        };
        // The lamp life log (docs/RT_SHADOWS.md, "Floating lights"): each lamp's arrival, the
        // game ceasing to draw it while its light is in view, its return and its drop. Frames
        // that draw no lamps at all (loads, menus) prove nothing and are skipped.
        if (visible_lamps > 0) {
            const auto peak = [](const std::array<float, 3>& c) {
                return std::max({c[0], c[1], c[2]});
            };
            const auto where = [](const Look& at) {
                return !at.front    ? "behind the camera"
                       : at.centre ? "on screen"
                                   : "off screen";
            };
            // Gunshots punch the fog. The loop counts this record's onsets of unplaced lights
            // and collects those bright and near enough to be a flash, for NoteFlashes below.
            const bool flash_on = options.fog.PhysicsActive() && RtTuning::FogFlowShots > 0.0f;
            u32 flash_onsets = 0;
            std::vector<size_t> flash_candidates;
            for (size_t i = 0; i < known_lamps.size(); ++i) {
                auto& known = known_lamps[i];
                const bool seen = known.last_seen == records;
                const bool dead = known.colour == std::array<float, 3>{};
                const Look at = look(known.position_k);
                const float radius = 1.0f / std::sqrt(std::max(known.position_k[3], 1e-6f));
                const RtPlacedLights::Light* placed = PlacedLight(known);
                const bool log = life_lines < LifeLines;
                if (seen) {
                    ++known.drawn_records;
                    // Drawn again after a short gap (1 to LifeGap - 1 frames): the game's own
                    // hiccups in drawing a lamp, which the effect lights' grace (EffectUnseen)
                    // has to cover.
                    if (known.previous_seen != 0 && !known.mesh) {
                        const u64 gap = records - known.previous_seen - 1;
                        if (gap >= 1 && gap < LifeGap) {
                            ++(placed ? life_gaps_placed : life_gaps_effect)[size_t(gap)];
                        }
                    }
                    if (known.first_seen == records) {
                        ++life_new;
                        if (log) {
                            ++life_lines;
                            const auto placed_text = describe_placed(known);
                            if (BbPtLog::Detailed()) {
                                std::printf("RT lamps: life: lamp %zu (id %u) new at (%.2f %.2f %.2f) "
                                            "radius %.1f m colour (%.2f %.2f %.2f), %.1f m from the "
                                            "camera, %s, its light %s; light draws: family A %llu, "
                                            "B %llu; %s\n",
                                            i, known.id, known.position_k[0], known.position_k[1],
                                            known.position_k[2], radius, known.colour[0],
                                            known.colour[1], known.colour[2], at.distance, where(at),
                                            at.sphere ? "in view" : "out of view",
                                            (unsigned long long)known.draws_a,
                                            (unsigned long long)known.draws_b,
                                            placed_text.c_str());
                            }
                        }
                    } else if (known.dropped_at != 0) {
                        ++life_revived;
                        if (log) {
                            ++life_lines;
                            const auto placed_text = describe_placed(known);
                            if (BbPtLog::Detailed()) {
                                std::printf("RT lamps: life: lamp %zu (id %u) drawn again %llu frames "
                                            "after it was dropped (%s): %.1f m from the camera, %s, "
                                            "colour (%.2f %.2f %.2f); %s\n",
                                            i, known.id,
                                            (unsigned long long)(records - known.dropped_at),
                                            known.drop_reason ? known.drop_reason : "?", at.distance,
                                            where(at), known.colour[0], known.colour[1],
                                            known.colour[2], placed_text.c_str());
                            }
                        }
                    } else if (known.gap_logged) {
                        ++life_returns;
                        if (log) {
                            ++life_lines;
                            if (BbPtLog::Detailed()) {
                                std::printf("RT lamps: life: lamp %zu (id %u) drawn again after %llu "
                                            "frames: %.1f m from the camera, %s, colour (%.2f %.2f "
                                            "%.2f)\n",
                                            i, known.id,
                                            (unsigned long long)(records - known.gap_from - 1),
                                            at.distance, where(at), known.colour[0],
                                            known.colour[1], known.colour[2]);
                            }
                        }
                    }
                    // A flash candidate for NoteFlashes is an onset (a new lamp, or one drawn
                    // again after a drop) of a light no map file places, bright and near
                    // enough. Such a light lit FlashLongest records in a row is no flash: its
                    // spot is remembered as a steady one, because the table reuses dead slots
                    // and a steady light drawn again is often a new lamp.
                    if (known.first_seen == records || known.dropped_at != 0) {
                        known.run_draws = 0;
                        known.punched = false;
                        known.blast = false;
                        if (!known.mesh && !placed) {
                            ++flash_onsets;
                            const float bright = peak(known.colour);
                            if (flash_on && at.distance < FlashReach) {
                                if (bright >= FlashBrightest && radius <= FlashWidest) {
                                    flash_candidates.push_back(i);
                                } else if (radius > FlashWidest && radius <= BlastWidest &&
                                           bright >= BlastFaintest) {
                                    // A blast (BlastWidest): wide, of the guns' tint.
                                    known.blast = true;
                                    for (int c = 0; c < 3; ++c) {
                                        known.blast &= std::abs(known.colour[c] / bright -
                                                                BlastTint[c]) < FlashPairTint;
                                    }
                                    if (known.blast) {
                                        flash_candidates.push_back(i);
                                    }
                                }
                            }
                        }
                    }
                    const u64 longest = known.blast ? BlastLongest : FlashLongest;
                    if (++known.run_draws == longest && !known.mesh && !placed) {
                        const std::array<float, 3> spot{known.position_k[0], known.position_k[1],
                                                        known.position_k[2]};
                        const bool known_spot = std::ranges::any_of(
                            steady_spots, [&](const std::array<float, 3>& s) {
                                return Apart(s, spot) < FlashSteadyNear;
                            });
                        if (!known_spot) {
                            if (steady_spots.size() >= SteadySpotsMost) {
                                steady_spots.erase(steady_spots.begin());
                            }
                            steady_spots.push_back(spot);
                        }
                        if (known.punched) {
                            ++fog_punch_wrong;
                            if (fog_punch_lines < 300) {
                                ++fog_punch_lines;
                                if (BbPtLog::Detailed()) {
                                    std::printf("RT fog: shot: lamp %zu (id %u) at (%.2f %.2f %.2f) "
                                                "has stayed lit %llu records: no flash, it punched "
                                                "the fog all the same; colour now (%.2f %.2f %.2f)\n",
                                                i, known.id, spot[0], spot[1], spot[2],
                                                (unsigned long long)longest, known.colour[0],
                                                known.colour[1], known.colour[2]);
                                }
                            }
                        }
                    }
                    known.dropped_at = 0;
                    known.drop_reason = nullptr;
                    known.gap_logged = false;
                    known.last_distance = at.distance;
                    known.last_in_view = at.sphere;
                } else if (!dead && !known.mesh && !placed && known.last_seen != 0 &&
                           records - known.last_seen >= EffectUnseen &&
                           (at.sphere || known.drawn_records < EffectSettled) && !held(known)) {
                    // An effect's light (no placed light at its spot: a gunshot's flash, sparks,
                    // a spell, a carried torch) that the game stopped drawing while its light is
                    // in view, or after only a few draws, is over. It is dropped at once
                    // instead of being kept at its average colour. The game draws every lamp
                    // whose light reaches the picture.
                    ++life_effect_drops;
                    if (log) {
                        ++life_lines;
                        if (BbPtLog::Detailed()) {
                            std::printf("RT lamps: life: lamp %zu (id %u) dropped: an effect's light "
                                        "the game stopped drawing%s; drawn %llu frames since it was "
                                        "first seen %llu frames ago, radius %.1f m, %.1f m from the "
                                        "camera, %s, last colour (%.2f %.2f %.2f), average (%.2f "
                                        "%.2f %.2f)%s; light draws: family A %llu, B %llu\n",
                                        i, known.id,
                                        at.sphere ? " with its light in view" : " after a few draws",
                                        (unsigned long long)known.drawn_records,
                                        (unsigned long long)(records - known.first_seen), radius,
                                        at.distance, where(at), known.colour[0], known.colour[1],
                                        known.colour[2], known.colour_avg[0], known.colour_avg[1],
                                        known.colour_avg[2], known.moving ? ", carried" : "",
                                        (unsigned long long)known.draws_a,
                                        (unsigned long long)known.draws_b);
                        }
                    }
                    forget(known, "an effect's light the game stopped drawing");
                } else if (!dead && known.last_seen != 0 &&
                           records - known.last_seen == LifeGap && at.sphere) {
                    // The game stopped drawing a lamp whose light is still in the view: not the
                    // frustum's doing.
                    ++life_stops;
                    known.gap_logged = true;
                    known.gap_from = known.last_seen;
                    if (log) {
                        ++life_lines;
                        const auto placed_text = describe_placed(known);
                        if (BbPtLog::Detailed()) {
                            std::printf("RT lamps: life: lamp %zu (id %u) not drawn by the game for "
                                        "%llu frames with its light in view: %.1f m from the camera "
                                        "(%.1f m at its last draw, its light %s then), %s, radius "
                                        "%.1f m%s; the game drew %u lamps this frame; traced on with "
                                        "(%.2f %.2f %.2f), last drawn (%.2f %.2f %.2f); %s\n",
                                        i, known.id, (unsigned long long)LifeGap, at.distance,
                                        known.last_distance,
                                        known.last_in_view ? "in view" : "out of view", where(at),
                                        radius, known.moving ? ", carried" : "", drawn_lamps,
                                        known.colour_avg[0], known.colour_avg[1], known.colour_avg[2],
                                        known.colour[0], known.colour[1], known.colour[2],
                                        placed_text.c_str());
                        }
                    }
                } else if (!dead && known.listed) {
                    // The game draws every lamp whose light reaches the picture, so a listed
                    // light it leaves out there is not lit in the game. The map's fill lights
                    // it switches off near the player stay, as the drawn ones do.
                    const bool kept =
                        placed &&
                        BbSettings::Get().rt_keep_placed_lights.load(std::memory_order_relaxed);
                    if (!at.sphere || kept || steady_edit(known)) {
                        known.list_in_view = 0;
                    } else if (++known.list_in_view >= ListInView) {
                        ++list_refusals;
                        list_refused.push_back(known.list_address);
                        if (log) {
                            ++life_lines;
                            if (BbPtLog::Detailed()) {
                                std::printf("RT lamps: life: lamp %zu (id %u) dropped: in the "
                                            "game's light list, but not drawn with its light in "
                                            "view; %.1f m from the camera, %s, radius %.1f m, "
                                            "colour (%.2f %.2f %.2f)\n",
                                            i, known.id, at.distance, where(at), radius,
                                            known.colour[0], known.colour[1], known.colour[2]);
                            }
                        }
                        forget(known, "in the game's light list, not drawn in view");
                        known.listed = false;
                    }
                }
                // For the log: how often the game draws lamps whose light is in view, by
                // distance, and for placed lights how bright it draws them against their file's
                // colour (a fade with distance). Marked point lights are left out; the game
                // does not draw them.
                if (at.sphere && !dead && !known.moving && !known.mesh &&
                    (seen || known.drawn_records > 0)) {
                    const size_t bucket =
                        std::min<size_t>(size_t(at.distance / 5.0f), LifeBuckets - 1);
                    auto& b = (placed ? life_placed : life_effect)[bucket];
                    if (seen) {
                        ++b.drawn;
                        if (placed && peak(placed->light.colour) > 0.0f) {
                            b.ratio += peak(known.colour) / peak(placed->light.colour);
                            ++b.ratios;
                        }
                    } else {
                        ++b.not_drawn;
                    }
                }
            }
            if (flash_on) {
                NoteFlashes(flash_candidates, flash_onsets, camera);
                NoteProjectiles(camera);
            }
            if (records >= next_life_report) {
                next_life_report = records + LifeReport;
                const auto buckets = [](const std::array<LifeBucket, LifeBuckets>& list) {
                    std::string text;
                    for (u32 b = 0; b < LifeBuckets; ++b) {
                        const auto& bucket = list[b];
                        if (bucket.drawn + bucket.not_drawn == 0) {
                            continue;
                        }
                        text += fmt::format(
                            "{}{}{} m {}/{}", text.empty() ? "" : ", ", b * 5,
                            b + 1 < LifeBuckets ? fmt::format("-{}", b * 5 + 5) : "+",
                            bucket.drawn, bucket.drawn + bucket.not_drawn);
                        if (bucket.ratios) {
                            text += fmt::format(" x{:.2f}", bucket.ratio / bucket.ratios);
                        }
                    }
                    return text.empty() ? std::string{"none"} : text;
                };
                const auto gaps = [](const std::array<u32, LifeGap>& list) {
                    std::string text;
                    for (size_t g = 1; g < list.size(); ++g) {
                        if (list[g] > 0) {
                            text += fmt::format("{}{}:{}", text.empty() ? "" : " ", g, list[g]);
                        }
                    }
                    return text.empty() ? std::string{"none"} : text;
                };
                u32 alive = 0, placed_count = 0, marked = 0;
                u32 only_a = 0, only_b = 0, both = 0; // the game's lamps by light family
                for (auto& known : known_lamps) {
                    const bool lit = known.colour != std::array<float, 3>{};
                    alive += lit;
                    marked += known.mesh && lit;
                    placed_count += !known.mesh && PlacedLight(known) != nullptr;
                    if (lit && !known.mesh) {
                        only_a += known.family_a && !known.family_b;
                        only_b += known.family_b && !known.family_a;
                        both += known.family_a && known.family_b;
                    }
                }
                {
                    u32 fills = 0;
                    for (auto& known : known_lamps) {
                        fills += known.colour != std::array<float, 3>{} &&
                                 FillLight(known, LampEdit(known));
                    }
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lamps: fill lights: %s; %u in the lamp table now; "
                                    "since the last report %u of their draws left out, %u taken out "
                                    "of the table; %u of the %zu placed lights are fill lights by "
                                    "the rule\n",
                                    options.remove_fill_lights ? "left out" : "lit", fills,
                                    fill_skipped, fill_removed, fill_by_rule,
                                    placed_lights.Size());
                    }
                    fill_skipped = fill_removed = 0;
                }
                if (BbPtLog::Detailed()) {
                    std::printf("RT lamps: families: of the game's lamps traced, %u drawn by light "
                                "family A only, %u by B only, %u by both; falloff %s\n",
                                only_a, only_b, both,
                                RtTuning::LampFalloff == 1   ? "B for lamps only B draws"
                                : RtTuning::LampFalloff == 2 ? "B for every lamp B draws"
                                                             : "A for every lamp");
                }
                if (BbPtLog::Detailed()) {
                    std::printf("RT lamps: life: %u lamps traced of %zu known (%u of them placed "
                                "lights, %zu in the map's files; %u marked or placed point lights, "
                                "%zu now, %u of them left to a game lamp by them); since the last report "
                                "%u new, "
                                "%u stopped being drawn with their light in view, %u drawn again, "
                                "%u dropped (%u of them effect lights the game stopped drawing), %u "
                                "revived, %u slots given to nearer lamps (%u of them "
                                "drawn that frame); up to %u lamps drawn in a frame, %u drawn "
                                "lamp-frames left out (the table full of nearer lamps). Drawn of in "
                                "view, by distance (frames x lamps; placed: x the drawn colour "
                                "against the file's): placed %s; others %s. Drawn again after a "
                                "short gap (frames:lamps): placed %s; others %s\n",
                                alive, known_lamps.size(), placed_count, placed_lights.Size(), marked,
                                mesh_lamps.size(), mesh_left_to_game, life_new, life_stops,
                                life_returns, life_dropped, life_effect_drops, life_revived,
                                life_evicted, life_evicted_drawn, life_most_drawn, life_untraced,
                                buckets(life_placed).c_str(), buckets(life_effect).c_str(),
                                gaps(life_gaps_placed).c_str(), gaps(life_gaps_effect).c_str());
                }
                {
                    u32 listed_now = 0, list_drawn_now = 0, list_kept = 0;
                    for (const auto& known : known_lamps) {
                        const bool lit = known.colour != std::array<float, 3>{};
                        listed_now += lit && known.listed;
                        list_drawn_now += lit && !known.mesh && known.list_known &&
                                          known.last_seen == records;
                        list_kept += lit && !known.mesh && !known.listed && known.list_known &&
                                     known.last_seen != records;
                    }
                    const auto ratio = [](const ListRatio& r) {
                        return r.count ? fmt::format("x{:.2f} ({:.2f} to {:.2f}, {} lamp-frames)",
                                                     r.sum / float(r.count), r.least, r.most,
                                                     r.count)
                                       : std::string{"none"};
                    };
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lamps: game list: %zu point lights (%u of other kinds, %llu "
                                    "reads failed); traced of them: %u drawn now, %u drawn earlier, "
                                    "%u not drawn yet; since the last report %u lit from the list, "
                                    "%u of those drawn later, %u dropped as not lit in the game "
                                    "(%zu held back now), %u lamps gone with their light. The drawn "
                                    "colour against the list's: placed %s, others %s; highlights: "
                                    "placed %s, others %s\n",
                                    game_lights.Lights().size(), game_lights.Others(),
                                    (unsigned long long)game_lights.Failures(), list_drawn_now,
                                    list_kept, listed_now, list_made, list_drawn, list_refusals,
                                    list_refused.size(), list_gone, ratio(list_colour[0]).c_str(),
                                    ratio(list_colour[1]).c_str(), ratio(list_highlight[0]).c_str(),
                                    ratio(list_highlight[1]).c_str());
                    }
                    list_made = list_drawn = list_refusals = list_gone = 0;
                    list_colour = {};
                    list_highlight = {};
                }
                life_placed = {};
                life_effect = {};
                life_gaps_placed = {};
                life_gaps_effect = {};
                life_new = life_stops = life_returns = life_dropped = life_revived = 0;
                life_effect_drops = 0;
                life_untraced = life_most_drawn = life_evicted = life_evicted_drawn = 0;
            }
        }
        // The menu's table of the game's light list, for the log.
        if (BbSettings::Get().rt_lamp_list_log.exchange(false)) {
            std::printf("RT lamps: game list: %zu point lights, camera at (%.2f %.2f %.2f):\n",
                        game_lights.Lights().size(), camera[0], camera[1], camera[2]);
            for (const RtGameLights::Light& light : game_lights.Lights()) {
                const std::array<float, 4> world{light.position[0], light.position[1],
                                                 light.position[2], 0.0f};
                KnownLamp* lamp = nullptr;
                for (auto& known : known_lamps) {
                    if (!known.mesh && distance(known.position_k, world) < 0.3f &&
                        (!lamp || known.colour != std::array<float, 3>{})) {
                        lamp = &known;
                    }
                }
                std::string state = "no lamp";
                if (lamp) {
                    const bool lit = lamp->colour != std::array<float, 3>{};
                    state = fmt::format(
                        "lamp {} (id {}) {}, colour ({:.3f} {:.3f} {:.3f}), highlight ({:.3f} "
                        "{:.3f} {:.3f}) scale {:.3f}, family {}{}; {}",
                        size_t(lamp - known_lamps.data()), lamp->id,
                        !lit                         ? "dropped"
                        : lamp->listed               ? "lit from the list"
                        : lamp->last_seen == records ? "drawn now"
                                                     : "drawn earlier",
                        lamp->colour[0], lamp->colour[1], lamp->colour[2], lamp->specular[0],
                        lamp->specular[1], lamp->specular[2], lamp->specular[3],
                        lamp->family_a ? "A" : "", lamp->family_b ? "B" : "",
                        PlacedText(*lamp));
                }
                std::printf("RT lamps: game list:   %012llx at (%.2f %.2f %.2f) %.1f m away, "
                            "radius %.2f, colour (%.3f %.3f %.3f) x %.2f, highlight (%.3f %.3f "
                            "%.3f) x %.2f, pulse %.2f, in the list %u reads%s%s: %s\n",
                            (unsigned long long)light.address, light.position[0],
                            light.position[1], light.position[2], distance(world, camera),
                            light.radius, light.diffuse_raw[0], light.diffuse_raw[1],
                            light.diffuse_raw[2], light.diffuse_raw[3], light.specular_raw[0],
                            light.specular_raw[1], light.specular_raw[2], light.specular_raw[3],
                            light.pulse, light.age,
                            light.faded    ? ", remembered (the game removed it far away)"
                            : light.still ? ""
                                          : ", moving",
                            std::ranges::find(list_refused, light.address) != list_refused.end()
                                ? ", held back"
                                : "",
                            state.c_str());
            }
        }
        TraceLampPositions(camera);
        GameLampRequests();
        recorded_distant_slots = 0;
        u32 natural_lamps = 0;
        float natural_reach = 0.0f, natural_reach_most = 0.0f;
        for (auto& known : known_lamps) {
            const bool distant = known.mesh && known.distant;
            if (distant && count < 64) {
                recorded_distant_slots |= u64(1) << count;
            }
            // An area light's shape. Zero means a point lamp; a slot a game lamp took over
            // holds none, whatever its last placed light was.
            const bool panel = known.mesh && known.user_placed && known.shape[3] > 0.0f;
            // A sprite light's volume is flagged in the second row's w.
            if (panel || (known.sprite && known.shape[7] > 0.0f)) {
                std::memcpy(frame.lamp_shapes.data() + 12 * count, known.shape.data(),
                            12 * sizeof(float));
            }
            float* out = frame.lights.data() + 12 * count++;
            std::memcpy(out, known.position_k.data(), 4 * sizeof(float));
            // Off screen the game stops drawing a lamp, and its last colour is a random
            // instant of the flicker. An unseen lamp shines with the flicker's running average
            // instead, and a moving one fades over its last CarriedFade records.
            const bool seen = known.last_seen == records;
            const float fade =
                known.moving && !seen
                    ? std::min(1.0f, float(CarriedUnseen - std::min(records - known.last_seen,
                                                                    CarriedUnseen)) /
                                         float(CarriedFade))
                    : 1.0f;
            out[4] = seen ? known.colour[0] : known.colour_avg[0] * fade;
            out[5] = seen ? known.colour[1] : known.colour_avg[1] * fade;
            out[6] = seen ? known.colour[2] : known.colour_avg[2] * fade;
            // Flags (rt_bounce.comp). 1: new in its slot, so its glow starts over. 2: a young
            // effect's light (drawn fewer than EffectSettled frames so far: a flash, sparks)
            // gives no bounce light and enters no radiance cache entry. The cache averages 32
            // updates and the indirect history 32 frames, so a flash's bounce would linger for
            // seconds. BB_RT_EFFECT_BOUNCE=1 keeps the bounce (A/B).
            static const bool effect_bounce = [] {
                const char* v = std::getenv("BB_RT_EFFECT_BOUNCE");
                return v && *v && *v != '0';
            }();
            // Fixed candles contribute indirect light as soon as they appear.
            const bool transient =
                !effect_bounce &&
                (known.sprite ? !known.fixed_candle && records - known.first_seen < EffectSettled
                              : !known.mesh && !known.listed &&
                                    known.drawn_records < EffectSettled &&
                                    !PlacedLight(known));
            // 4: light shader family B's diffuse falloff (RtTuning::LampFalloff;
            // docs/RT_SHADOWS.md, "Lamp falloff by family").
            const bool falloff_b =
                !known.mesh && known.family_b &&
                (RtTuning::LampFalloff == 2 || (RtTuning::LampFalloff == 1 && !known.family_a));
            // A long distance light has no fixture in the picture to learn a glow from, so its
            // slot stays "new" (flag 1; LearnGlow, LampGlowAlong). The same goes for an area
            // light: a lit window's bright pane is not a glow sphere at its centre.
            const bool no_glow = known.fresh || distant || panel;
            out[7] = float((no_glow ? 1u : 0u) | (transient ? 2u : 0u) | (falloff_b ? 4u : 0u) |
                           (distant ? LampFlagDistant : 0u));
            std::memcpy(out + 8, known.specular.data(), 4 * sizeof(float));
            // An edit of a game lamp (docs/RT_SHADOWS.md, "Game lamp edits"): its intensity and
            // tint scale the diffuse and specular colours, and its reach replaces the game's
            // radius (k; the shader's cull and family B's falloff follow it). LampEdit matches a
            // lamp that stays put by position and a short effect light by its look.
            const RtLampMarks::Edit* edit = LampEdit(known);
            const float edit_reach = edit ? edit->reach : 0.0f;
            // A steady edit restores the brightness the game dims with distance and keeps the
            // light's own pulse.
            if (edit && edit->steady && known.list_known && known.list_missing == 0) {
                const float target = edit->look.brightness * known.list_pulse;
                if (const float now = std::max({out[4], out[5], out[6]}); now > 1e-6f) {
                    for (int c = 0; c < 3; ++c) {
                        out[4 + c] *= target / now;
                        out[8 + c] *= target / now;
                    }
                } else {
                    // Drawn too dim to scale: the colour comes from its hue, the highlight at
                    // half of it.
                    for (int c = 0; c < 3; ++c) {
                        out[4 + c] = known.hue[size_t(c)] * target;
                        out[8 + c] = 0.5f * out[4 + c];
                    }
                }
            }
            if (edit) {
                for (int c = 0; c < 3; ++c) {
                    out[4 + c] *= edit->intensity * edit->tint[size_t(c)];
                    out[8 + c] *= edit->intensity * edit->tint[size_t(c)];
                }
                if (edit_reach > 0.0f) {
                    out[3] = 1.0f / (edit_reach * edit_reach);
                }
            }
            // The share of this game lamp's light not replaced by a sprite light.
            if (known.replaced > 0.0f) {
                const float left = 1.0f - std::min(known.replaced, 1.0f);
                for (int c = 0; c < 3; ++c) {
                    out[4 + c] *= left;
                    out[8 + c] *= left;
                }
            }
            // A fill light that is left out stays in the table, dark, for the menu's markers.
            if (options.remove_fill_lights && FillLight(known, edit)) {
                for (int c = 0; c < 3; ++c) {
                    out[4 + c] = 0.0f;
                    out[8 + c] = 0.0f;
                }
            }
            // Lamps without the game's range (RtTuning::LampNatural; LampFalloff in
            // rt_bounce.comp). The game's radius sets how strong the lamp is at a distance; an
            // edit's reach is not used. A sprite light's radius is SpriteNaturalRadius scaled
            // by its fire's size.
            if (RtTuning::LampNatural && (!known.mesh || known.sprite) &&
                known.position_k[3] > 0.0f) {
                const float r2 = 1.0f / known.position_k[3];
                const float peak = std::max({out[4], out[5], out[6]});
                const float end = std::max(RtTuning::LampNaturalEnd, 1e-5f);
                float core, scale, spec_scale, reach2;
                if (falloff_b) {
                    // The game's family B highlight has no inverse square law. Here it stays
                    // flat up to 0.43 of the radius and follows the inverse square law beyond.
                    core = -0.0625f;
                    scale = 1.0f;
                    spec_scale = NaturalHighlightB * r2;
                    reach2 = peak / end;
                } else {
                    core = std::clamp(RtTuning::LampNaturalFar, 0.1f, 4.0f) * r2 / 12.0f;
                    scale = spec_scale = core;
                    reach2 = core * (peak / end - 1.0f);
                }
                reach2 = std::clamp(reach2, r2, std::max(r2, NaturalReachMost * NaturalReachMost));
                out[3] = 1.0f / reach2;
                for (int c = 0; c < 3; ++c) {
                    out[4 + c] *= scale;
                    out[8 + c] *= spec_scale;
                }
                float* shape = frame.lamp_shapes.data() + 12 * (count - 1);
                shape[10] = 1.0f / spec_scale;
                shape[11] = core;
                ++natural_lamps;
                natural_reach += std::sqrt(reach2);
                natural_reach_most = std::max(natural_reach_most, std::sqrt(reach2));
            }
            // A lamp without light (dropped, an edit's intensity 0, all of it replaced by a
            // sprite light, a fill light at 0) reaches nowhere, so the lamp loops skip it.
            if (std::max({out[4], out[5], out[6], out[8], out[9], out[10]}) <= 0.0f) {
                out[3] = DarkLampK;
            }
            known.fresh = false;
        }
        if (natural_lamps > 0 && records % LifeReport == 0) {
            if (BbPtLog::Detailed()) {
                std::printf("RT lamps: without their range: %u lamps, reach %.1f m on average, "
                            "%.1f m at most (far light x%.2f, ends at %.4f)\n",
                            natural_lamps, natural_reach / float(natural_lamps), natural_reach_most,
                            RtTuning::LampNaturalFar, RtTuning::LampNaturalEnd);
            }
        }
        // The menu's lamp markers ("Show lamps"): every known lamp in front of the camera.
        if (markers) {
            std::vector<BbLampMarkers::Marker> list;
            u32 drawn_now = 0, marked_now = 0;
            // Draw the rectangle and a stroke in the direction it lights when both are visible.
            const auto outline = [&](BbLampMarkers::Marker& marker, const float* c,
                                     const std::array<float, 12>& sh, const float* direction) {
                const float hw = std::sqrt(sh[4] * sh[4] + sh[5] * sh[5] + sh[6] * sh[6]);
                const float hh = std::sqrt(sh[8] * sh[8] + sh[9] * sh[9] + sh[10] * sh[10]);
                const float stroke = std::clamp(std::max(hw, hh), 0.25f, 50.0f);
                constexpr float su[5] = {-1.0f, 1.0f, 1.0f, -1.0f, 0.0f};
                constexpr float sv[5] = {-1.0f, -1.0f, 1.0f, 1.0f, 0.0f};
                bool front = true;
                for (int k = 0; k < 5; ++k) {
                    std::array<float, 4> p{};
                    for (int a = 0; a < 3; ++a) {
                        p[size_t(a)] = c[a] + su[k] * sh[size_t(4 + a)] +
                                       sv[k] * sh[size_t(8 + a)] +
                                       (k == 4 ? stroke * direction[a] : 0.0f);
                    }
                    const Look corner = look(p);
                    front &= corner.front;
                    marker.panel_u[k] = corner.u;
                    marker.panel_v[k] = corner.v;
                }
                marker.panel = front;
            };
            for (size_t i = 0; i < known_lamps.size(); ++i) {
                auto& known = known_lamps[i];
                const bool seen = known.last_seen == records;
                const bool dead = known.colour == std::array<float, 3>{};
                drawn_now += seen && !known.mesh;
                marked_now += seen && known.mesh;
                const Look at = look(known.position_k);
                if (!at.front || (dead && known.moving)) {
                    continue;
                }
                const float* out = frame.lights.data() + 12 * i;
                BbLampMarkers::Marker marker;
                marker.u = at.u;
                marker.v = at.v;
                marker.slot = u32(i);
                marker.id = known.id;
                marker.state = seen && known.mesh ? BbLampMarkers::Marked
                               : seen             ? BbLampMarkers::Drawn
                               : dead             ? BbLampMarkers::Dropped
                               : known.moving     ? BbLampMarkers::Fading
                                                  : BbLampMarkers::Kept;
                marker.members = known.mesh ? known.members : 0;
                marker.user_placed = known.mesh && known.user_placed;
                marker.placed_id = marker.user_placed ? known.placed_id : -1;
                marker.distant = marker.user_placed && known.distant;
                // An area light: its outline.
                if (marker.user_placed && known.shape[3] > 0.0f) {
                    outline(marker, known.position_k.data(), known.shape, known.shape.data());
                }
                marker.placed = !known.mesh && PlacedLight(known) != nullptr;
                marker.game = !known.mesh;
                marker.edited = marker.game && LampEdit(known) != nullptr;
                marker.fill = FillLight(known, LampEdit(known));
                if (marker.game && lamp_selection.valid && !lamp_selection.effect &&
                    !lamp_selection.carried) {
                    float d2 = 0.0f;
                    for (size_t c = 0; c < 3; ++c) {
                        const float d = known.position_k[c] - lamp_selection.position[c];
                        d2 += d * d;
                    }
                    marker.selected = d2 < RtLampMarks::Match * RtLampMarks::Match;
                } else if (marker.game && lamp_selection.valid && known.id == lamp_selection.id) {
                    marker.selected = true;
                }
                const float lamp_k = out[3] == DarkLampK ? known.position_k[3] : out[3];
                marker.radius = 1.0f / std::sqrt(std::max(lamp_k, 1e-6f));
                marker.distance = at.distance;
                marker.brightness = std::max({out[4], out[5], out[6]});
                marker.unseen = seen   ? 0
                                : dead ? u32(records - known.dropped_at)
                                       : u32(records - known.last_seen);
                list.push_back(marker);
            }
            // The placed beams are no lamps: their markers come from the lights themselves.
            for (const auto& l : options.point_lights) {
                if (!l.beam) {
                    continue;
                }
                const float reach = std::max(l.reach, 0.1f);
                const std::array<float, 4> centre{l.position[0], l.position[1], l.position[2],
                                                  1.0f / (reach * reach)};
                const Look at = look(centre);
                if (!at.front) {
                    continue;
                }
                BbLampMarkers::Marker marker;
                marker.u = at.u;
                marker.v = at.v;
                marker.state = BbLampMarkers::Marked;
                marker.user_placed = true;
                marker.placed_id = l.placed_id;
                marker.distant = l.distant;
                marker.beam = true;
                float half_diagonal = 0.0f;
                const auto shape = PanelShape(l, reach, half_diagonal);
                const auto direction = PlacedBeamDirection(shape, l.beam_tilt);
                outline(marker, centre.data(), shape, direction.data());
                marker.radius = reach;
                marker.distance = at.distance;
                marker.brightness = CandleBrightness * std::max({l.colour[0], l.colour[1],
                                                                 l.colour[2]});
                list.push_back(marker);
            }
            auto& shared = BbLampMarkers::Get();
            std::scoped_lock lock{shared.mutex};
            shared.markers = std::move(list);
            shared.traced = count;
            shared.drawn = drawn_now;
            shared.marked = marked_now;
            shared.placed_lights = u32(placed_lights.Size());
        }
        // Log of carried lamps within 15 m, frame by frame: drawn by the game or not, where on
        // screen, the traced light and the eye adaptation's gain (a frame or two old).
        if (carried_trace_lines < 6000) {
            const auto to_view = Inverse(m);
            const auto& pr = view.proj;
            const float eye_now = automatic_exposure_active && BbSettings::Get().rt_gi_eye.load()
                                      ? static_cast<const float*>(eye->mapped)[5]
                                      : 1.0f;
            for (size_t i = 0; i < known_lamps.size(); ++i) {
                const auto& known = known_lamps[i];
                const auto& w = known.position_k;
                const float dist = distance(w, camera);
                if (!known.moving || known.colour == std::array<float, 3>{} || dist > 15.0f) {
                    continue;
                }
                const float vx = to_view[0] * w[0] + to_view[1] * w[1] + to_view[2] * w[2] +
                                 to_view[3];
                const float vy = to_view[4] * w[0] + to_view[5] * w[1] + to_view[6] * w[2] +
                                 to_view[7];
                const float vz = to_view[8] * w[0] + to_view[9] * w[1] + to_view[10] * w[2] +
                                 to_view[11];
                const bool front = vz * -pr[3] > 0.0f;
                const float nx = front ? vx * pr[0] / vz : 0.0f, ny = front ? vy * pr[1] / vz : 0.0f;
                const float* out = frame.lights.data() + 12 * i;
                ++carried_trace_lines;
                if (BbPtLog::Detailed()) {
                    std::printf("RT lamps: trace %llu lamp %zu %s, %.1f m, %s (%.2f %.2f), traced "
                                "(%.2f %.2f %.2f) radius %.2f m, drawn (%.2f %.2f %.2f), eye x%.2f\n",
                                (unsigned long long)records, i,
                                known.last_seen == records ? "drawn" : "not drawn", dist,
                                !front                                      ? "behind"
                                : std::abs(nx) <= 1.0f && std::abs(ny) <= 1.0f ? "on screen"
                                                                              : "off screen",
                                nx, ny, out[4], out[5], out[6], 1.0f / std::sqrt(w[3]),
                                known.colour[0], known.colour[1], known.colour[2], eye_now);
                }
            }
        }
    }
    if (markers && !(options.lamps && !options.hide_lamps)) {
        auto& shared = BbLampMarkers::Get();
        std::scoped_lock lock{shared.mutex};
        shared.markers.clear();
        shared.traced = shared.drawn = shared.marked = 0;
    }
    const bool sun = options.sun && options.sun_light;
    if (count == 0 && !sun && !options.sky) {
        NoteNotTraced("no lamps, no sun and no sky");
        camera_valid = path_history_valid = false;
        return false;
    }

    // The scene targets at the size the passes bind them (RtSceneImages: the live path's
    // reduced proxies below the Native AA preset, else the game's images).
    const auto depth_at = scene_images.Describe(depth_id);
    const auto diffuse_at = scene_images.Describe(diffuse_id);
    const auto albedo_at = scene_images.Describe(albedo_id);
    auto& depth = *depth_at.image;
    auto& diffuse = *diffuse_at.image;
    auto& albedo = *albedo_at.image;
    const auto depth_format = depth.info.pixel_format;
    const u32 width = depth_at.width, height = depth_at.height;
    const auto same_size = [&](const RtSceneImages::Described& at) {
        return at.width == width && at.height == height;
    };
    const bool fits =
        (depth_format == vk::Format::eD32Sfloat || depth_format == vk::Format::eD32SfloatS8Uint) &&
        diffuse.info.pixel_format == vk::Format::eB10G11R11UfloatPack32 &&
        (diffuse.usage_flags & vk::ImageUsageFlagBits::eStorage) &&
        albedo.info.pixel_format == vk::Format::eR8G8B8A8Srgb && same_size(diffuse_at) &&
        same_size(albedo_at);
    if (!fits) {
        if (!warned) {
            warned = true;
            std::printf("RT bounce: skipped (depth %s %ux%u, diffuse %s %ux%u storage %d, "
                        "albedo %s %ux%u)\n",
                        vk::to_string(depth_format).c_str(), width, height,
                        vk::to_string(diffuse.info.pixel_format).c_str(),
                        diffuse.info.size.width, diffuse.info.size.height,
                        int(bool(diffuse.usage_flags & vk::ImageUsageFlagBits::eStorage)),
                        vk::to_string(albedo.info.pixel_format).c_str(), albedo.info.size.width,
                        albedo.info.size.height);
        }
        NoteNotTraced(diffuse.info.pixel_format != vk::Format::eB10G11R11UfloatPack32 ||
                              !(diffuse.usage_flags & vk::ImageUsageFlagBits::eStorage)
                          ? "the ambient pass's light target does not fit"
                      : albedo.info.pixel_format != vk::Format::eR8G8B8A8Srgb
                          ? "the G-buffer albedo's format does not fit"
                          : "the depth, light or albedo sizes differ");
        camera_valid = path_history_valid = false;
        return false;
    }
    const u32 half_width = (width + 1) / 2, half_height = (height + 1) / 2;
    if (!Reserve(half_width * half_height)) {
        NoteNotTraced("buffers not reserved");
        return false;
    }
    // Last frame's camera (reprojection for path tracing's and the reflections' histories).
    const bool camera_fits = camera_valid && prev_width == width && prev_height == height;
    if (!camera_fits) {
        scene_valid = false; // last frame's picture was captured at another size
    }
    // Path tracing: the G-buffer normal at the scene's size and the full-resolution buffers.
    VideoCore::Image* normal_image = nullptr;
    if (options.path && path_pipeline && options.normal) {
        const auto normal_at = scene_images.Describe(options.normal);
        auto& image = *normal_at.image;
        if (image.info.pixel_format == vk::Format::eR8G8B8A8Unorm && same_size(normal_at) &&
            ReservePath(width * height)) {
            normal_image = &image;
        } else if (!path_warned) {
            path_warned = true;
            std::printf("RT path: off (normal %s %ux%u, scene %ux%u)\n",
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, width, height);
        }
    }
    const bool path = normal_image != nullptr;
    if (!path) {
        NoteNotTraced(!options.path      ? "path tracing off"
                      : !options.normal ? "no G-buffer normal"
                                        : "the G-buffer normal does not fit");
        camera_valid = path_history_valid = false;
        return false;
    }
    NoteNotTraced(nullptr);
    // The fresh start: all lighting history starts over. A load's fade-in overexposes the
    // first frames (eye adaptation ramped up on the dark screen), and a bright patch caught in
    // the radiance cache would sustain itself, since the cache's updates read the picture and
    // the picture shows the cache's light.
    const bool fresh_start = pending_fresh_start;
    if (fresh_start) {
        pending_fresh_start = false;
        path_history_valid = false;
        scene_valid = false;
        pre_effects_frame = ~0ull;
        records_since_start = 0;
        std::printf("RT path: fresh start (%s): the radiance cache, the history, the pictures "
                    "and the eye adaptation start over\n",
                    options.restart ? "the menu" : "back after a load");
    } else if (records_since_start < (1u << 20)) {
        ++records_since_start;
    }
    std::array<u32, 3> camera_classes{};
    if (sun && options.camera_classes && options.camera_class_count > 0) {
        const auto at = scene_images.Describe(options.camera_classes);
        // A current proxy may have a different size. The shader maps normalized coordinates.
        // Allow a pixel of rounding when the two images were scaled independently.
        const s64 aspect_delta = s64(at.width) * height - s64(at.height) * width;
        if (at.width && at.height &&
            at.image->info.pixel_format == vk::Format::eR8G8B8A8Unorm &&
            std::abs(aspect_delta) <= std::max({at.width, at.height, width, height})) {
            camera_classes = {at.width, at.height,
                              std::min(options.camera_class_count, RtBaked::CameraLightMaxClasses)};
        }
    }
    if (camera_classes != path_camera_classes && camera_classes[2] != 0) {
        std::printf("RT path: character camera light, class image %ux%u, %u classes\n",
                    camera_classes[0], camera_classes[1], camera_classes[2]);
    }
    const bool camera_light_fits = bool(camera_classes[2]) == bool(path_camera_classes[2]);
    path_camera_classes = camera_classes;
    const auto& settings = BbSettings::Get();
#ifndef BB_PT_PUBLIC
    const bool select_origins = (options.precise_ray_origins || precise_reflections) &&
                                settings.rt_debug_selective_origins.load();
    if (select_origins != selective_origins) {
        // A different ray start can change both the reflected and bounced light.
        path_history_valid = rr_history_valid = restir_history_valid = false;
        reflect_history_valid = final_history_available = false;
        reflect_origins_transition_tick = scheduler.CurrentTick();
        path_precise_origins_change = frame_index;
        selective_origins = select_origins;
        std::printf("RT path: selective ray origins %s\n", select_origins ? "on" : "off");
    }
#endif
    const bool manual_foliage = path && settings.rt_manual_static_foliage.load();
    if (manual_static_foliage != manual_foliage) {
        // Leaf transmission changes both direct shadows and cached light. Drop the old
        // lighting on a mode change while preserving exposure and mist movement.
        manual_static_foliage = manual_foliage;
        cache_filled = scene_valid = path_history_valid = false;
#ifndef BB_PT_PUBLIC
        rr_history_valid = restir_history_valid = false;
#endif
        reflect_history_valid = final_history_available = false;
        fog_history_valid = fog_air_ran = false;
        std::printf("RT path: static foliage classification %s\n",
                    manual_foliage ? "marks only" : "automatic");
    }
#ifndef BB_PT_PUBLIC
    const IndirectLighting gains{
        .strength = std::clamp(settings.rt_debug_indirect_strength.load(), 0.0f, 3.0f),
        .brightness = std::clamp(settings.rt_debug_bounce_brightness.load(), 1.0f, 4.0f),
        .colour = std::clamp(settings.rt_debug_bounce_colour.load(), 0.0f, 1.0f),
        .sky = std::clamp(settings.rt_debug_sky_bounce.load(), 0.0f, 4.0f),
        .sun = std::clamp(settings.rt_debug_sun_bounce.load(), 0.0f, 4.0f),
        .lamps = std::clamp(settings.rt_debug_lamp_bounce.load(), 0.0f, 4.0f),
    };
    const bool gains_changed = gains != indirect_lighting;
    if (gains_changed) {
        // The cache already tracks albedo, colour and picture use. Source gains also
        // change the light stored there, even when the camera has stayed still.
        if (gains.sky != indirect_lighting.sky || gains.sun != indirect_lighting.sun ||
            gains.lamps != indirect_lighting.lamps) {
            cache_filled = false;
        }
        path_history_valid = rr_history_valid = restir_history_valid = false;
        indirect_lighting = gains;
        std::printf("RT indirect: strength %.2f, surface %.2f, colour %.2f, sky %.2f, "
                    "sun %.2f, lamps %.2f\n", gains.strength, gains.brightness, gains.colour,
                    gains.sky, gains.sun, gains.lamps);
    }
    // A changed ray origin can see a different surface even with matching camera depth.
    if (options.reject_self_floor != path_reject_self_floor ||
        options.precise_ray_origins != path_precise_origins) {
        rr_history_valid = false;
    }
#endif
    if (options.reject_self_floor != path_reject_self_floor) {
        // Restart built-in accumulation so it does not blend light across the comparison.
        path_history_valid = false;
        path_reject_self_floor = options.reject_self_floor;
        path_reject_self_floor_change = frame_index;
    }
    if (options.precise_ray_origins != path_precise_origins) {
        // Restart built-in accumulation when the first diffuse bounce starts at a different point.
        path_history_valid = false;
        path_precise_origins = options.precise_ray_origins;
#ifndef BB_PT_PUBLIC
        path_precise_origins_change = frame_index;
#endif
    }
    const bool path_fits = path_history_valid && camera_fits && camera_light_fits;

    frame.inv_view = view.inv_view;
    frame.view = Inverse(view.inv_view);
    frame.proj = view.proj;
    frame.prev_view = camera_fits ? prev_view : frame.view;
    frame.prev_proj = camera_fits ? prev_proj : view.proj;
    frame.size = {float(width), float(height)};
    frame.jitter = view.jitter;
    frame.prev_jitter = camera_fits ? prev_jitter : view.jitter;
    frame.half_size = {float(half_width), float(half_height)};
    frame.params = {RayLength, OffScreenAlbedo, float(std::clamp(options.bounces, 1u, 4u)),
                    RtTuning::LampSize};
    // Cell history valid; under path tracing only the RT reflections' cells use it.
    frame.params2 = {RtTuning::BounceStrength, FireflyClamp,
                     camera_fits ? 1.0f : 0.0f, HistoryFrames};
    frame.frame = frame_index++;
    frame.test = path_test | (path_reject_self_floor ? PathTestRejectSelfFloor : 0u);
    if (path_precise_origins) {
        frame.test |= PathPreciseOrigins;
    }
    if (reflect_origins) {
        frame.test |= PathTestReflectOrigins;
    }
    using BbSettings::LightSampling;
    const auto sampling = settings.rt_light_sampling.load();
#ifndef BB_PT_PUBLIC
    if (select_origins) {
        frame.test |= PathSelectiveOrigins;
    }
#endif
    // When marks change, the previous bounds may be stale. The shader still verifies
    // the exact hit against the current marks before treating it as glass.
    const bool has_glass = !options.glass_coverage || !options.glass_coverage->Empty();
    if (has_glass) {
        frame.test |= PathHasGlass;
        if (options.glass_coverage && !options.glass_coverage->MaskGlassInstances()) {
            frame.test |= PathNoGlassPanes;
        }
    }
#ifndef BB_PT_PUBLIC
    const bool sample_r2 = sampling == LightSampling::R2;
    const bool adaptive = sampling == LightSampling::Adaptive;
    const bool restir = sampling == LightSampling::RestirGi;
    const float restir_gain = std::clamp(settings.rt_restir_sky_gain.load(), 1.0f, 3.0f);
    if (!path) {
        restir_history_valid = false;
    }
    if (sample_r2) {
        frame.test |= PathTestR2;
    }
#endif
    if (manual_static_foliage) {
        frame.test |= PathManualStaticFoliage;
    }
#ifdef BB_NRD
    const bool narrow = options.path_nrd && settings.rt_debug_nrd_narrow;
    const bool reset_nrd = !path_fits || missed_frame || fresh_start ||
                           nrd_mark_revision != options.mark_revision || sample_r2 != nrd_r2 ||
                           adaptive != nrd_adaptive || narrow != nrd_narrow;
#endif
    frame.flags = (options.sky ? FlagSky : 0u) | (sun ? FlagSun : 0u);
    frame.light_count = count;
    if (hang_probe) {
        frame.flags |= FlagHangProbe;
    }
    frame.sky = {options.sky_light[0], options.sky_light[1], options.sky_light[2], SkyRayLength};
    frame.sky_colour = {options.sky_colour[0], options.sky_colour[1], options.sky_colour[2],
                        options.sky_colour_set ? 1.0f : 0.0f};
    frame.sky_shape = {options.sky_horizon, options.sky_overhead,
                       std::clamp(options.sun_brightness, 0.0f, 4.0f), 0.0f};
    WriteWindowLights(frame, options);
    const auto& s = options.sun_direction;
    const float sun_length = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    const float sun_inv = sun_length > 0.0f ? 1.0f / sun_length : 0.0f;
    frame.sun = {s[0] * sun_inv, s[1] * sun_inv, s[2] * sun_inv, SunRayLength};
    recorded_sun = {frame.sun[0], frame.sun[1], frame.sun[2]};
    frame.gi = {std::clamp(RtTuning::BounceAlbedoBoost, 1.0f, 8.0f), options.reflect_strength,
                ReflectMinGloss, ReflectClamp};
    frame.gi2 = {std::clamp(RtTuning::BounceColour, 0.0f, 1.0f),
                 RtTuning::WaterClarity, 0.0f,
                 path ? std::clamp(options.moon_size, 0.0f, 20.0f) * (0.5f * 3.14159265f / 180.0f)
                      : 0.0f};
#ifndef BB_PT_PUBLIC
    frame.params2[0] = gains.strength;
    frame.gi[0] = gains.brightness;
    frame.gi2[0] = gains.colour;
    frame.sky_shape[3] = std::bit_cast<float>(BounceSourceBits(gains.sky, gains.sun, gains.lamps));
#endif
    if (options.reflect && options.reflect_only) {
        frame.flags |= FlagReflectOnly;
    }
    if (options.reflect && options.show_glass) {
        frame.flags |= FlagShowGlass;
    }
    if (options.reflect && options.see_through) {
        frame.flags |= FlagSeeThrough;
    }
    if (options.reflect && options.sharp) {
        frame.flags |= FlagSharp;
    }
    // Diffuse reuse can be switched independently of the picture shared with reflections.
#ifndef BB_PT_PUBLIC
    // The picture combines direct sources and includes final strength. Reusing it would
    // bypass source separation and apply the final multiplier again on later bounces.
    const bool diffuse_picture = RtTuning::LightFromPicture &&
                                 settings.rt_debug_diffuse_picture.load() &&
                                 BbSettings::AllowsDiffusePicture(gains.strength, gains.sun, gains.lamps);
#else
    constexpr bool diffuse_picture = RtTuning::LightFromPicture;
    constexpr bool gains_changed = false;
#endif
    // Last frame's picture, when it was captured right after the last Record at this size.
    const bool picture = scene_valid && scene_frame + 1 == frame.frame && scene_width == width &&
                         scene_height == height;
    const bool screen = diffuse_picture && picture && !gains_changed;
    // The picture before the effects, from that same frame (for FireDrawn).
    const bool effects_known = picture && pre_effects && pre_effects_frame == scene_frame;
    if (effects_known) {
        frame.flags |= FlagEffectsKnown;
    }
    if (screen) {
        frame.flags |= FlagScreen;
    }
    if (options.reflect && picture) {
        frame.flags |= FlagReflectScreen;
    }
    // The sky map, once its last update (read back) saw any sky: the sky for RT reflections
    // and for the GI (Options::sky_by_direction).
    const bool sky_seen = sky_cleared && static_cast<const u32*>(stats->mapped)[55] > 0;
    if (options.reflect && sky_seen) {
        frame.flags |= FlagSkyMap;
    }
    if (options.sky && options.sky_by_direction && sky_seen) {
        frame.flags |= FlagGiSkyMap;
    }
    gi_sky_map_used = (frame.flags & FlagGiSkyMap) != 0;
    if ((RtTuning::HitTextures || options.albedo_debug) && options.surface_table &&
        options.albedo_view && options.albedo_sampler) {
        frame.flags |= FlagTextures;
        const auto& d = options.dynamic_surface;
        frame.dynamic_surface = {d.row, d.indices ? d.rows : 0u, u32(d.indices),
                                 u32(d.indices >> 32)};
    }
    if (options.alpha_table && options.alpha_view && options.alpha_sampler) {
        frame.flags |= FlagAlphaTest;
    }
    // Light through leaves in path tracing (its CACHE pass too).
    frame.leaf = {path ? std::clamp(options.leaf_through, 0.0f, 4.0f) : 0.0f,
                  options.lamp_rays != 0 ? 1.0f : 0.0f,
                  path ? float(std::min(options.lamp_rays, 2u)) : 0.0f,
                  options.foliage_solid ? 1.0f : 0.0f};
    int cache_lamp_candidates = 0;
#ifndef BB_PT_PUBLIC
    if (path && options.lamp_rays != 0) {
        const int candidates = settings.rt_debug_indirect_lamp_candidates.load();
        // The cache update gets its own target so cache-only sampling leaves other passes
        // using their usual lamp selection.
        if (candidates == 8 || candidates == 16) {
            frame.leaf[1] = float(candidates);
            cache_lamp_candidates = candidates;
        } else if (candidates == BbSettings::Values::CacheOnlyLampCandidates) {
            cache_lamp_candidates = 8;
        }
    }
#endif
    frame.leaf_buffers = {u32(options.foliage_votes), u32(options.foliage_votes >> 32),
                          u32(options.mesh_marks), u32(options.mesh_marks >> 32)};
    // The Not metal marks matter only while a setting treats metal apart.
    const bool sharp_metal = options.sharp_metal > 0.0f;
    const bool not_metal = options.not_metal_marked &&
                           (sharp_metal || (options.reflect && options.reflect_metal < 1.0f));
    frame.entry_buffers = {u32(options.entry_rasters), u32(options.entry_rasters >> 32),
                           not_metal ? 1u : 0u, camera_classes[2]};
    if (frame.leaf[0] > 0.0f ||
        (path && (options.windows_marked || (not_metal && sharp_metal)))) {
        // Marked tinted windows pass light through the same path with their own transmission
        // (rt_bounce.comp WindowThrough), so this is on even with leaf_through 0. The same
        // path finds the pixel's mesh for the highlights of meshes marked Not metal.
        frame.flags |= FlagLeafThrough;
    }
    recorded_generation = options.cache_generation;
    recorded_sky = 0.2126f * frame.sky[0] + 0.7152f * frame.sky[1] + 0.0722f * frame.sky[2];
    if (picture) {
        frame.scene_view = scene_view;
        frame.scene_proj = scene_proj;
        frame.scene_jitter = {scene_jitter[0], scene_jitter[1], 0.0f, 0.0f};
    }
    // The GI probe at the menu's cursor over the frame (as for RT AO); -1 when there is none.
#ifdef BB_PT_PUBLIC
    constexpr bool probing = false;
#else
    const bool probing = options.probe_u >= 0.0f && options.probe_v >= 0.0f;
#endif
    frame.scene_jitter[2] =
        probing ? float(std::min(u32(options.probe_u * width), width - 1)) : -1.0f;
    frame.scene_jitter[3] =
        probing ? float(std::min(u32(options.probe_v * height), height - 1)) : -1.0f;
    // Radiance cache: made on first use; emptied when what its light is made of changes
    // (sun, sky, the picture, 1 or more bounces) or the area does.
    bool cache_clear = false;
    if (RtTuning::RadianceCache) {
        if (!cache_keys) {
            cache_keys = RtBuffer::Create(instance, vk::DeviceSize(CacheSlots) * 4,
                                          vk::BufferUsageFlagBits::eTransferDst,
                                          RtBuffer::Memory::Device);
            // Per slot two uvec4, then (after all slots) a uvec2 per slot: the bounced share
            // of its light (rt_bounce.comp CacheIndirectBase).
            cache_entries = RtBuffer::Create(instance, vk::DeviceSize(CacheSlots) * 40,
                                             vk::BufferUsageFlagBits::eTransferDst,
                                             RtBuffer::Memory::Device);
            // The entries due an update this frame (rt_bounce.comp CacheDue): the indirect
            // dispatch's header, then up to every slot.
            auto due_bytes = CacheDueBytes;
            due_bytes += sizeof(u32); // one live count after the last possible slot
            cache_due = RtBuffer::Create(instance, due_bytes,
                                         vk::BufferUsageFlagBits::eIndirectBuffer |
                                             vk::BufferUsageFlagBits::eTransferDst,
                                         RtBuffer::Memory::Device);
            if (!cache_keys || !cache_entries || !cache_due) {
                std::printf("RT GI: radiance cache off (buffer creation failed)\n");
            }
        }
        if (cache_keys && cache_entries && cache_due) {
            frame.flags |= FlagCache;
            const u32 light_flags = (frame.flags & (FlagSky | FlagSun)) |
                                    (diffuse_picture ? 8u : 0u) |
                                    (frame.params[2] > 1.0f ? 64u : 0u) |
                                    ((frame.flags & FlagGiSkyMap) ? 128u : 0u) |
                                    ((frame.flags & FlagTextures) ? 256u : 0u);
            // Settings baked into the cached light. A change starts the cache over; otherwise
            // the entries take about 32 updates (every 8th frame once settled, about 6 s) to
            // follow it and a slider seems to do nothing.
            const std::array<float, 18> light_settings = {
                frame.gi[0], frame.gi2[0], frame.sky[0], frame.sky[1], frame.sky[2],
                frame.leaf[0], options.hide_lamps ? 1.0f : 0.0f,
                options.remove_player_light ? 1.0f : 0.0f, frame.sky_colour[0],
                frame.sky_colour[1], frame.sky_colour[2], frame.sky_colour[3],
                frame.sky_shape[0], frame.sky_shape[1], float(RtTuning::LampFalloff),
                RtTuning::LampNatural ? 1.0f : 0.0f, RtTuning::LampNaturalFar,
                RtTuning::LampNaturalEnd};
            cache_clear = !cache_filled || light_flags != cache_light_flags ||
                          light_settings != cache_light_settings ||
                          options.mark_revision != cache_mark_revision ||
                          options.cache_generation != cache_generation || fresh_start;
            cache_mark_revision = options.mark_revision;
            cache_filled = true;
            cache_light_flags = light_flags;
            cache_light_settings = light_settings;
            cache_generation = options.cache_generation;
            // Every 60 frames the cache scan adds its live count to stats[8]. Adjust entry
            // lifetime from the change in that count to keep room for new entries.
            const u32 live_word = static_cast<const u32*>(stats->mapped)[8];
            if (cache_clear) {
                cache_lifetime = CacheLifetime;
                cache_live_word = live_word;
                cache_live_frame = frame.frame;
            } else if (frame.frame / 60 != cache_live_frame / 60 && live_word != cache_live_word) {
                const u32 counts = std::max(frame.frame / 60 - cache_live_frame / 60, 1u);
                const double fill = double(live_word - cache_live_word) / counts / CacheSlots;
                cache_lifetime = fill > CacheFillHigh ? std::max(cache_lifetime * 0.75f,
                                                                 CacheLifetimeMin)
                                 : fill < CacheFillLow ? std::min(cache_lifetime * 1.15f,
                                                                  CacheLifetime)
                                                       : cache_lifetime;
                cache_live_word = live_word;
                cache_live_frame = frame.frame;
            }
            frame.gi2[2] = cache_lifetime;
        }
    }
    ReportLights(frame, count);
    const char* selected_filter = options.path_raw ? "DLSS Ray Reconstruction (raw light out)" : "ours";
    u32 denoiser_tag = options.path_raw ? 0x100u : 0u;
#ifdef BB_NRD
    if (options.path_nrd) {
        selected_filter = "NRD-SH requested (diffuse)";
        denoiser_tag = 0x200u;
    }
#endif
    const std::array<u32, 8> path_settings = {
        path ? 1u : 0u, path ? width : 0u, path ? height : 0u, u32(frame.params[2]),
        u32(std::lround(std::clamp(options.moon_size, 0.0f, 20.0f) * 100.0f)),
        (frame.flags & (FlagSky | FlagSun)) | ((frame.flags & FlagLeafThrough) ? 8u : 0u) |
            (RtTuning::PathSpecular ? 16u : 0u),
        (diffuse_picture ? 1u : 0u) | ((frame.flags & FlagCache) ? 2u : 0u),
        options.path_view | denoiser_tag};
    if (path_settings != path_logged) {
        path_logged = path_settings;
        if (path) {
            std::printf("RT path: on, %ux%u pixels, %u bounces, moon %.2f deg, lamps %u, sun %d, "
                        "sky %d, picture %d, radiance cache %d, view %u, denoiser %s, light "
                        "through leaves %.2f, specular %d\n",
                        width, height, path_settings[3], path_settings[4] / 100.0, count,
                        (frame.flags & FlagSun) ? 1 : 0, (frame.flags & FlagSky) ? 1 : 0,
                        diffuse_picture ? 1 : 0, (frame.flags & FlagCache) ? 1 : 0,
                        options.path_view, selected_filter,
                        frame.leaf[0], RtTuning::PathSpecular ? 1 : 0);
        } else {
            std::printf("RT path: off\n");
        }
    }
    ReportNans();
    if ((frame.flags & FlagCache) && records >= next_cache_stats) {
        // Every 300 frames: live entries (counted every 60th frame), entries added and dropped
        // a frame, and how many sampled first hits off the picture the cache lit.
        next_cache_stats = records + 300;
        std::array<u32, 16> now{};
        std::memcpy(now.data(), stats->mapped, sizeof(now));
        std::array<u32, 16> d{};
        for (size_t k = 0; k < d.size(); ++k) {
            d[k] = now[k] - cache_stats_last[k];
        }
        const u32 frames = frame.frame - cache_stats_frame;
        const u32 counts = frame.frame / 60 - cache_stats_frame / 60;
        const u32 replaced = static_cast<const u32*>(stats->mapped)[76];
        std::array<u32, 4> work{};
        std::memcpy(work.data(), static_cast<const u32*>(stats->mapped) + 180, sizeof(work));
        if (BbPtLog::Detailed() && cache_stats_frame != 0 && frames > 0
#ifdef BB_SHARC
            && !sharc.shared
#endif
        ) {
            const double live = counts > 0 ? double(d[8]) / counts : 0.0;
            // The pass's work: entries updated a frame, and per update its bounce rays, its
            // shadow rays (the lamps' and the sun's, at the entry and at the bounces' hits) and
            // the lamps its lamp loops visited.
            const double updates = double(work[0] - cache_work_last[0]);
            const double per_update = updates > 0.0 ? 1.0 / updates : 0.0;
            std::printf("RT GI: radiance cache: %.0f entries (%.1f%% of the slots), %.0f added "
                        "(%.0f of them over stale entries) and %.0f dropped a frame, %u not "
                        "added (full); first hits off the picture lit from it %.0f%%; "
                        "lifetime %.0f frames; %.0f updates a frame, each %.1f bounce rays, "
                        "%.1f shadow rays, %.1f lamps visited\n",
                        live, 100.0 * live / CacheSlots, double(d[9]) / frames,
                        double(replaced - cache_replaced_last) / frames, double(d[10]) / frames,
                        d[11], 100.0 * d[7] / std::max(d[6], 1u), double(cache_lifetime),
                        updates / frames, double(work[1] - cache_work_last[1]) * per_update,
                        double(work[2] - cache_work_last[2]) * per_update,
                        double(work[3] - cache_work_last[3]) * per_update);
        }
        cache_work_last = work;
        cache_replaced_last = replaced;
        cache_stats_last = now;
        cache_stats_frame = frame.frame;
    }
    if (records >= next_eye_report) {
        next_eye_report = records + 600;
        if (BbPtLog::Detailed()) {
            const float* e = static_cast<const float*>(eye->mapped);
            std::printf("RT GI: eye: in the last "
                        "600 records: %llu scene copies, %llu capture calls (%llu without a "
                        "record, %llu without depth), %llu captures, %llu applies\n",
                        (unsigned long long)eye_copy_draws,
                        (unsigned long long)eye_capture_calls,
                        (unsigned long long)eye_capture_stale,
                        (unsigned long long)eye_capture_no_depth,
                        (unsigned long long)eye_captures, (unsigned long long)eye_applies);
            if (automatic_exposure_active && eye_unmeasured < EyeUnmeasuredFrames &&
                BbSettings::Get().rt_gi_eye.load() && e[5] > 0.0f) {
                std::printf("RT GI: eye: Automatic x%.2f (target x%.2f), bright %.4f, mean %.4f\n",
                            e[5], e[6], e[7], e[4]);
            }
        }
        eye_copy_draws = eye_capture_calls = eye_capture_stale = eye_captures = eye_applies =
            eye_capture_no_depth = 0;
    }
    if (options.sky && records >= next_sky_stats) {
        // Every 300 frames: the GI's sky (uniform or by direction), the map's rows of the upper
        // half from the top (luminance; * filled from another row) and its light on an open
        // up-facing surface (rt_bounce.comp SKY, read back with the stats).
        next_sky_stats = records + 300;
        if (BbPtLog::Detailed()) {
            const auto* st = static_cast<const u32*>(stats->mapped);
            std::string rows;
            for (int r = 0; r < 8; ++r) {
                float v;
                std::memcpy(&v, &st[56 + r], sizeof(v));
                char item[24];
                std::snprintf(item, sizeof(item), " %.3f%s", std::abs(v), v < 0.0f ? "*" : "");
                rows += item;
            }
            float up_rgb[3];
            std::memcpy(up_rgb, &st[52], sizeof(up_rgb));
            std::printf("RT GI: sky %s (uniform luminance %.3f); sky map rows from the top:%s; seen "
                        "directions %u, their average luminance %.3f\n",
                        (frame.flags & FlagGiSkyMap) ? "by direction" : "uniform", recorded_sky, rows.c_str(),
                        st[55], 0.2126f * up_rgb[0] + 0.7152f * up_rgb[1] + 0.0722f * up_rgb[2]);
        }
    }
    if (options.albedo_debug && records >= next_albedo_stats) {
        // Every 300 frames: the debug view's sampled pixels (left half), those with a texture
        // known, their mean albedo (luminance) from the G-buffer and from the texture.
        next_albedo_stats = records + 300;
        std::array<u32, 4> now{};
        std::memcpy(now.data(), static_cast<const u32*>(stats->mapped) + 12, sizeof(now));
        std::array<u32, 4> d{};
        for (size_t k = 0; k < d.size(); ++k) {
            d[k] = now[k] - albedo_stats_last[k];
        }
        albedo_stats_last = now;
        std::array<u32, 8> c{};
        std::memcpy(c.data(), static_cast<const u32*>(stats->mapped) + 64, sizeof(c));
        std::array<u32, 8> dc{};
        for (size_t k = 0; k < dc.size(); ++k) {
            dc[k] = c[k] - character_stats_last[k];
        }
        character_stats_last = c;
        if (dc[0]) {
            const double n = std::max(dc[1], 1u) * 4096.0, nl = std::max(dc[5], 1u) * 4096.0;
            std::printf("RT albedo: debug view, characters: %u pixels, %.1f%% with a texture; "
                        "mean albedo G-buffer %.4f, ours %.4f, the texture alone %.4f; %.1f%% "
                        "with a blended layer: its rgb %.4f, alpha %.3f\n",
                        dc[0], 100.0 * dc[1] / dc[0], dc[2] / n, dc[3] / n, dc[4] / n,
                        100.0 * dc[5] / std::max(dc[1], 1u), dc[6] / nl, dc[7] / nl);
        }
        if (d[0]) {
            std::printf("RT albedo: debug view: %u pixels sampled, %.1f%% with a texture; their "
                        "mean albedo G-buffer %.4f, texture %.4f (x%.2f)\n",
                        d[0], 100.0 * d[1] / d[0], d[2] / 4096.0 / std::max(d[1], 1u),
                        d[3] / 4096.0 / std::max(d[1], 1u),
                        d[2] ? double(d[3]) / double(d[2]) : 0.0);
        }
    }
    if (options.reflect != reflect_logged) {
        reflect_logged = options.reflect;
        const auto rays =
            BbSettings::ReflectRaysByTier(s32(options.reflect_rays), options.extra_rough);
        std::printf("RT reflect: %s, strength %.2f, metal %.2f, rays glossy %d / mid %d / rough "
                    "%d, gloss >= %.2f, sharp metal %.2f\n",
                    options.reflect ? "on" : "off", options.reflect_strength,
                    options.reflect_metal, rays.glossy, rays.mid, rays.rough, ReflectMinGloss,
                    options.sharp_metal);
    }
    // Path-traced water reflections: what the MIRROR pass wrote (rt_bounce.comp, material
    // words 155-157), every 300 records while the game shows a mirror view.
    if (options.reflect && options.water && !options.mirrors.empty() && material &&
        records >= next_mirror_stats) {
        next_mirror_stats = records + 300;
        std::array<u32, 3> now{};
        std::memcpy(now.data(), static_cast<const u32*>(material->mapped) + 155, sizeof(now));
        std::array<u32, 3> d{};
        for (size_t k = 0; k < d.size(); ++k) {
            d[k] = now[k] - mirror_stats_last[k];
        }
        mirror_stats_last = now;
        if ((BbPtLog::Detailed() || MirrorDebug()) && d[0] + d[1] != 0) {
            std::printf("RT water: mirror view: %.0f%% of its pixels traced, their light %.4f "
                        "(luminance), %.0f%% left as they were; %llu frames traced%s\n",
                        100.0 * d[0] / (d[0] + d[1]), d[2] / 256.0 / std::max(d[0], 1u),
                        100.0 * d[1] / (d[0] + d[1]), static_cast<unsigned long long>(mirror_frames),
                        MirrorDebug() ? " (BB_RT_MIRROR_DEBUG: written magenta)" : "");
        }
    }
    if (options.reflect && material && records >= next_reflect_stats) {
        next_reflect_stats = records + 300;
        std::array<u32, ReflectSampleWords> now{};
        const auto* words = static_cast<const u32*>(material->mapped);
        std::memcpy(now.data(), words + ReflectSampleBase, sizeof(now));
        std::array<u32, ReflectSampleWords> d{};
        for (size_t k = 0; k < d.size(); ++k) {
            d[k] = now[k] - reflect_stats_last[k];
        }
        reflect_stats_last = now;
        if (BbPtLog::Detailed() && d[0] != 0) {
            std::printf("RT reflect: %u sampled rays: sky %.0f%%, picture %.0f%%, cache %.0f%%, "
                        "direct %.0f%%; their light %.4f; sky: %.0f%% of it from the picture "
                        "(else the %s), its light %.4f\n",
                        d[0], 100.0 * d[1] / d[0], 100.0 * d[2] / d[0], 100.0 * d[3] / d[0],
                        100.0 * d[4] / d[0], d[5] / 256.0 / d[0],
                        100.0 * d[6] / std::max(d[1], 1u),
                        (frame.flags & FlagSkyMap) ? "sky map" : "uniform sky",
                        d[7] / 256.0 / std::max(d[1], 1u));
        }
    }
    if (options.measure_material && material && records >= next_material) {
        next_material = records + 60;
        ReportMaterial();
    }
    if (probing && options.reflect && material) {
        TraceWaterProbe();
    }
    if (probing && records >= next_probe) {
        next_probe = records + 120;
        local_exposure_probe_uv = {options.probe_u, options.probe_v};
        ReportProbe(u32(frame.scene_jitter[2]), u32(frame.scene_jitter[3]));
        if (options.path && path_probe) {
            ReportPathProbe(u32(frame.scene_jitter[2]), u32(frame.scene_jitter[3]),
                            {frame.inv_view[3], frame.inv_view[7], frame.inv_view[11]});
        }
        if (options.reflect && material) {
            ReportReflectProbe(u32(frame.scene_jitter[2]), u32(frame.scene_jitter[3]));
        }
    }
    if (screen && records >= next_stats) {
        // Sampled first hits (every 8th cell, first ray): how many the picture showed, and
        // their light from the picture against the traced estimate (unboosted), x 4096.
        next_stats = records + 60;
        std::array<u32, 8> now{};
        std::memcpy(now.data(), stats->mapped, sizeof(now));
        std::array<u32, 8> d{};
        for (size_t k = 0; k < d.size(); ++k) {
            d[k] = now[k] - stats_last[k];
        }
        stats_last = now;
        if (BbPtLog::Detailed() && stats_last[0] != 0 && d[1] != 0) {
            const double traced = d[2] / 4096.0 / d[1], seen = d[3] / 4096.0 / d[1];
            std::printf("RT GI: picture: %.0f%% of first hits on it (%.0f%% of rays escaped); "
                        "their light: picture %.4f vs traced %.4f (x%.2f)\n",
                        100.0 * d[1] / std::max(d[0], 1u), 100.0 * d[4] / std::max(d[5], 1u),
                        seen, traced, traced > 0.0 ? seen / traced : 0.0);
        }
    }

    const auto device = instance.GetDevice();
    // The scene images the passes read and write, bound now (outside rendering: a reduced
    // proxy may be filled and is transitioned here; a native image's barrier waits for
    // FlushBarriers below). Their views go at the end of Record.
    scheduler.EndRendering();
    using Aspect = vk::ImageAspectFlagBits;
    using Usage = vk::ImageUsageFlagBits;
    constexpr auto read_access = vk::AccessFlagBits2::eShaderRead;
    constexpr auto read_write = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    std::vector<RtSceneImage> bound_images;
    bound_images.reserve(12);
    const auto bind = [&](VideoCore::ImageId id, vk::Format format, vk::ImageAspectFlags aspect,
                          std::optional<vk::ImageUsageFlags> usage, vk::AccessFlags2 access) {
        bound_images.push_back(scene_images.Bind(id, format, aspect, usage, access));
        return bound_images.back().view;
    };
    const auto depth_view = bind(depth_id, depth_format, Aspect::eDepth, std::nullopt, read_access);
    const auto camera_class_view =
        camera_classes[2] ? bind(options.camera_classes, vk::Format::eR8G8B8A8Unorm,
                                 Aspect::eColor, std::nullopt, read_access)
                          : depth_view;
    const auto albedo_view =
        bind(albedo_id, vk::Format::eR8G8B8A8Srgb, Aspect::eColor, std::nullopt, read_access);
    const auto diffuse_view = bind(diffuse_id, vk::Format::eB10G11R11UfloatPack32, Aspect::eColor,
                                   vk::ImageUsageFlags{Usage::eStorage}, read_write);

    // Path tracing's G-buffer normal.
    vk::ImageView normal_view{};
    if (path) {
        normal_view =
            bind(options.normal, vk::Format::eR8G8B8A8Unorm, Aspect::eColor, std::nullopt, read_access);
    }

    // RT reflections, step 1: the G-buffer's specular inputs (measured when asked and they fit).
    // Path-traced specular needs them too (gloss, specular colour, the specular target).
    std::array<VideoCore::Image*, 4> material_images{};
    std::array<vk::ImageView, 5> material_views{};
    vk::ImageView specular_storage_view{};
    bool measure_material = false, reflect = false, path_spec = false;
    const bool want_path_spec = RtTuning::PathSpecular;
    if ((options.measure_material || options.reflect || want_path_spec) && material &&
        material_pipeline) {
        const std::array<VideoCore::ImageId, 4> ids = {options.normal, options.gloss,
                                                      options.specular_colour, options.specular};
        const std::array<vk::Format, 4> formats = {
            vk::Format::eR8G8B8A8Unorm, vk::Format::eR8G8B8A8Unorm, vk::Format::eR8G8B8A8Unorm,
            vk::Format::eB10G11R11UfloatPack32};
        bool fits = true;
        for (size_t i = 0; i < ids.size(); ++i) {
            if (!ids[i]) {
                fits = false;
                break;
            }
            const auto at = scene_images.Describe(ids[i]);
            auto& image = *at.image;
            if (image.info.pixel_format != formats[i] || !same_size(at)) {
                if (!material_warned) {
                    material_warned = true;
                    std::printf("RT reflect: input %zu does not fit (%s %ux%u)\n", i,
                                vk::to_string(image.info.pixel_format).c_str(), at.width,
                                at.height);
                }
                fits = false;
                break;
            }
            material_images[i] = &image;
        }
        if (fits) {
            // RT reflections and path-traced specular write the specular light, so the target
            // needs storage use.
            const bool specular_storage =
                bool(material_images[3]->usage_flags & vk::ImageUsageFlagBits::eStorage);
            for (size_t i = 0; i < 3; ++i) {
                material_views[i] = bind(ids[i], formats[i], Aspect::eColor, std::nullopt, read_access);
            }
            // The specular target: read by the material pass, written by the reflections and
            // the path-traced highlights (one view serves both when it has storage use).
            material_views[3] = bind(ids[3], formats[3], Aspect::eColor, std::nullopt,
                                     specular_storage ? read_write : read_access);
            material_views[4] = bind(diffuse_id, vk::Format::eB10G11R11UfloatPack32, Aspect::eColor,
                                     std::nullopt, read_access);
            reflect = options.reflect && reflect_pipeline && reflect_final_pipeline &&
                      specular_storage;
            path_spec = want_path_spec && specular_storage;
            if (options.reflect && !reflect && !reflect_warned) {
                reflect_warned = true;
                std::printf("RT reflect: off (the specular light target has no storage use)\n");
            }
            if (want_path_spec && !path_spec && !path_spec_warned) {
                path_spec_warned = true;
                std::printf(
                    "RT path: specular off (the specular light target has no storage use)\n");
            }
            // REFLECT_FINAL writes the specular hit distance with the reflections.
            reflect = reflect && ReserveSpecularHit(width, height);
            if (reflect || path_spec) {
                specular_storage_view = material_views[3];
            }
            measure_material = options.measure_material;
        }
    }

    if (path_spec) {
        frame.flags |= FlagPathSpec; // path-traced highlights over the game's
    }
    if (RtTuning::PhysicalMaterials) {
        frame.flags |= FlagPhysical; // GGX lobes, full grazing Fresnel
    }
    if (options.half_bounce && path) {
        frame.flags |= FlagHalfBounce; // the bounce on half the pixels, at twice the weight
    }
    if (options.close_bounces) {
        frame.flags |= FlagCloseHits; // hits within a cache patch light themselves
        // The timing pass counts a pixel's whole path, so there they continue in place.
        if (path && path_close_pipeline && !path_timing_pipeline) {
            frame.flags |= FlagCloseQueue; // listed for PATH_CLOSE
        }
    }
    // Hidden layers (docs/RT_SHADOWS.md, "Black street patches: hidden layers"): on unless
    // BB_RT_HIDDEN_LAYERS=0 (the A/B switch).
    static const bool hidden_layers = [] {
        const char* env = std::getenv("BB_RT_HIDDEN_LAYERS");
        const bool on = !env || std::atoi(env) != 0;
        std::printf("RT path: hidden layers %s\n", on ? "stepped through" : "off (BB_RT_HIDDEN_LAYERS=0)");
        return on;
    }();
    if (hidden_layers) {
        frame.flags |= FlagHiddenLayers; // rays step through layers the game culls
    }
    if (options.core_characters) {
        frame.flags |= FlagCoreCharacters; // characters facing a lamp block in its core
#ifndef BB_PT_PUBLIC
        if (path && settings.rt_debug_combined_lamp_core.load()) {
            frame.test |= PathCombinedLampCore;
        }
#endif
    }
    if (RtTuning::LampLists) {
        frame.flags |= FlagLampLists; // lamp loops visit the lamps in reach
    }
    static const bool leaf_chain = [] {
        const char* env = std::getenv("BB_RT_LEAF_CHAIN");
        return env && std::atoi(env) != 0;
    }();
    if (leaf_chain) {
        frame.flags |= FlagLeafChain; // paths through leaves continue past the cache
    }
    static const bool path_noise = [] {
        const char* v = std::getenv("BB_RT_PATH_NOISE");
        return v && *v && *v != '0';
    }();
    if (path_noise) {
        frame.flags |= FlagPathNoise; // the log's "RT path: noise" line
    }
    if (reflect && options.water) {
        frame.flags |= FlagWet; // GGX-sampled sharp rays on glossy ground
        if (RtTuning::LampsSeen && path_spec) {
            frame.flags |= FlagLampsSeen; // those rays meet the sprite lights
        }
        static const bool wet_lit = [] {
            const char* v = std::getenv("BB_RT_WET_LIT");
            const bool on = v && *v && *v != '0';
            if (on) {
                std::printf("RT reflect: BB_RT_WET_LIT=1: wet ground's hits lit per frame "
                            "(hard shadow sample) instead of the cache's smoothed light\n");
            }
            return on;
        }();
        if (wet_lit) {
            frame.flags |= FlagWetLitHits;
        }
        if (options.water_marked) {
            frame.flags |= FlagWater; // marked water reflects and refracts
        }
    }
    if (reflect && options.windows_marked) {
        frame.flags |= FlagWindows; // marked tinted windows take a small reflection
    }
    if (RtTuning::RadianceCache && records_since_start < CacheFadeRecords) {
        // FlagCacheHold: no new radiance cache entries while a load's fade-in settles (about
        // 2 s); lookups still read and misses trace live. The picture's measured average (the
        // eye buffer, host-visible, a few frames behind) releases the hold early when the
        // screen is already lit. An RT toggle from the menu has no fade, and holding the empty
        // cache there gives seconds of dim light that end in a pop.
        const float average = eye ? static_cast<const float*>(eye->mapped)[0] : -1.0f;
        if (records_since_start < 15 || average < 0.003f) {
            frame.flags |= FlagCacheHold;
        }
    }
    // FINAL PATH will overwrite both light targets at every non-sky pixel: the game's ambient
    // and lamp draws can be skipped next frame (the rasterizer asks PathOwnsLighting).
    path_owns_lighting = path && path_spec;
    if (path_owns_lighting != owns_logged && not_traced_logged < 4000) {
        ++not_traced_logged;
        owns_logged = path_owns_lighting;
        std::printf("RT path: frame %u %s\n", frame_index,
                    path_owns_lighting ? "owns the lighting"
                                       : "traced without the highlights (the specular, normal, "
                                         "gloss or colour target missing or not fitting): the "
                                         "game's light draws kept");
    }
    // Path-traced water reflections: the game's mirror pictures, written as storage images. A
    // picture listed twice keeps the plane of its last view.
    struct MirrorTarget {
        VideoCore::Image* image;
        vk::ImageView view;
        float plane_y;
        bool undrawn;
    };
    std::vector<MirrorTarget> mirror_targets;
    late.water_ready = false;
    if (reflect && options.water && mirror_pipeline && !WaterSurface()) {
        for (const auto& mirror : options.mirrors) {
            auto& image = *scene_images.Describe(mirror.picture).image;
            const bool fits = image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                              bool(image.usage_flags & vk::ImageUsageFlagBits::eStorage);
            if (fits != mirror_logged) {
                mirror_logged = fits;
                std::printf("RT water: the game's mirror view (%s %ux%u, storage %d) %s\n",
                            vk::to_string(image.info.pixel_format).c_str(),
                            image.info.size.width, image.info.size.height,
                            int(bool(image.usage_flags & vk::ImageUsageFlagBits::eStorage)),
                            fits ? "path traced" : "kept (does not fit)");
            }
            if (!fits) {
                continue;
            }
            const auto same = std::ranges::find(mirror_targets, &image, &MirrorTarget::image);
            if (same != mirror_targets.end()) {
                same->plane_y = mirror.plane_y;
                same->undrawn = mirror.undrawn;
                continue;
            }
            mirror_targets.push_back({&image,
                                      bind(mirror.picture, vk::Format::eR16G16B16A16Sfloat,
                                           Aspect::eColor, vk::ImageUsageFlags{Usage::eStorage},
                                           read_write),
                                      mirror.plane_y, mirror.undrawn});
        }
    }
    const RtProfileScope profile{"RT bounce"};
    scheduler.EndRendering();
    runtime.FlushBarriers(); // the native scene images' transitions (RtSceneImages::Bind)

    const auto cmdbuf = scheduler.CommandBuffer();
    // Last frame's passes may still read the frame data and the cells (same queue: ordered by
    // these barriers).
    const vk::MemoryBarrier2 before_update{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before_update});
    const bool sampling_supported =
        !path_timing_pipeline && !path_span_pipeline && !path_variant_pipeline &&
        options.path_view != PathViewCost && !hang_probe && !(frame.test & PathTestNoBounce);
    const bool valid_camera = view.valid && frame.proj[0] > 0.0f && frame.proj[1] > 0.0f &&
                              frame.proj[3] < 0.0f;
    vk::Pipeline lobe_trace{}, lobe_reflect{}, lobe_composite{}, continuation_close{};
    bool fast_probabilistic_trace = false;
    bool expanded_probabilistic = false;
    LobeSampling lobes{};
    constexpr u32 diagnostic_tests = PathTestNoDirect | PathTestNoBounce | PathTestNoLeafBack |
                                     PathTestNoMoonRay | PathTestRejectSelfFloor;
    // The probabilistic raw path can reuse filter scratch if it fits one distance per
    // reflection cell and three floats per scene pixel.
    const vk::DeviceSize lobe_bytes =
        sizeof(float) * (vk::DeviceSize(half_width) * half_height +
                         3 * vk::DeviceSize(width) * height);
    if (sampling == LightSampling::Probabilistic && path && options.path_raw && reflect &&
        path_spec && sampling_supported && valid_camera && !path_test && !path_close_check &&
#ifndef BB_PT_PUBLIC
        !settings.rt_debug_solid_moon && !settings.rt_debug_cutout_mask &&
#endif
        path_filter[0] && path_filter[0]->size >= lobe_bytes) {
        const bool diagnostics = (frame.test & diagnostic_tests) != 0;
        const bool fast = !probing && !diagnostics &&
                          (frame.flags & (FlagHalfBounce | FlagPathNoise | FlagLeafChain)) ==
                              FlagHalfBounce;
        const bool sharp = settings.rt_prioritize_sharp_reflections;
#ifndef BB_PT_PUBLIC
        // These explicit comparisons use the original proposal layout.
        const bool legacy_comparison =
            !sharp && (((frame.flags & FlagHalfBounce) && settings.rt_debug_main_pipeline == 2) ||
                       settings.rt_debug_reflection_pipeline != 0);
#else
        constexpr bool legacy_comparison = false;
#endif
        const auto trace = [&](SamplingPass& general, std::span<const u32> general_code,
                               SamplingPass& half_fast, std::span<const u32> fast_code) {
            const auto pipeline = fast ? half_fast.Get(device, *path_pipeline_layout, fast_code)
                                       : vk::Pipeline{};
            fast_probabilistic_trace = bool(pipeline);
            return pipeline ? pipeline : general.Get(device, *path_pipeline_layout, general_code);
        };
        // Choose the three passes together so reflection proposals and hit distances always match.
        if (!legacy_comparison) {
            const auto cells = expanded_reflect.Get(device, *reflect_pipeline_layout,
                                                   RT_BOUNCE_REFLECT_LOBE_EXPANDED_COMP);
            const auto composite = expanded_composite.Get(device, *reflect_final_pipeline_layout,
                                                          RT_BOUNCE_REFLECT_FINAL_LOBE_EXPANDED_COMP);
            if (cells && composite) {
                if (!diagnostics && frame.params[2] > 1.0f) {
                    // The queued paths must continue with the same sampling as the inline paths.
                    const bool queued = (frame.flags & FlagCloseQueue) != 0;
                    const auto close = queued ? later_passes.close.Get(device, *path_pipeline_layout,
                                                                      RT_BOUNCE_LATER_CLOSE_COMP)
                                              : vk::Pipeline{};
                    if (!queued || close) {
#ifndef BB_PT_PUBLIC
                        if (probing) {
                            lobe_trace = later_probe_trace.Get(
                                device, *path_pipeline_layout, RT_BOUNCE_LATER_PROBE_COMP);
                        } else
#endif
                        {
#ifndef BB_PT_PUBLIC
                            if (fast) {
                                // Windows can set FlagLeafThrough even without leaf transmission.
                                const bool leaf = frame.leaf[0] > 0.0f && settings.rt_debug_leaf_direct;
                                if ((frame.flags & FlagTextures) && settings.rt_debug_direct_materials) {
                                    lobe_trace = leaf
                                        ? direct_leaf_fast_trace.Get(device, *path_pipeline_layout,
                                                                     RT_BOUNCE_DIRECT_LEAF_FAST_COMP)
                                        : direct_fast_trace.Get(device, *path_pipeline_layout,
                                                                RT_BOUNCE_DIRECT_FAST_COMP);
                                    lobes.direct_materials = bool(lobe_trace);
                                }
                                // Preserve leaf sampling if the combined shader is unavailable.
                                if (!lobe_trace && leaf) {
                                    lobe_trace = leaf_fast_trace.Get(device, *path_pipeline_layout,
                                                                     RT_BOUNCE_LEAF_FAST_COMP);
                                }
                                fast_probabilistic_trace = bool(lobe_trace);
                                lobes.leaf_direct = leaf && fast_probabilistic_trace;
                            }
#endif
                            if (!lobe_trace) {
                                lobe_trace = trace(later_passes.trace, RT_BOUNCE_LATER_TRACE_COMP,
                                                   later_passes.fast, RT_BOUNCE_LATER_FAST_COMP);
                            }
                        }
                        if (lobe_trace) {
                            continuation_close = close;
                            lobes.later_lobes = true;
                            lobes.prioritize_sharp = sharp;
#ifndef BB_PT_PUBLIC
                            lobes.roulette = !probing && settings.rt_debug_bounce_roulette;
#endif
                        }
                    }
                }
                if (!lobe_trace) {
#ifndef BB_PT_PUBLIC
                    if (probing) {
                        lobe_trace = expanded_probe_trace.Get(
                            device, *path_pipeline_layout, RT_BOUNCE_PATH_LOBE_PROBE_EXPANDED_COMP);
                        lobes.prioritize_sharp = lobe_trace && sharp;
                    } else
#endif
                    {
                        if (sharp) {
                            lobe_trace = trace(sharp_trace, RT_BOUNCE_SHARP_TRACE_COMP,
                                               sharp_fast_trace, RT_BOUNCE_SHARP_FAST_COMP);
                            lobes.prioritize_sharp = bool(lobe_trace);
                        }
                        if (!lobe_trace) {
                            lobe_trace = trace(expanded_trace, RT_BOUNCE_PATH_LOBE_EXPANDED_COMP,
                                               expanded_fast_trace,
                                               RT_BOUNCE_PATH_LOBE_FAST_EXPANDED_COMP);
                        }
                    }
                }
                if (lobe_trace) {
                    lobe_reflect = cells;
                    lobe_composite = composite;
                    expanded_probabilistic = true;
#ifndef BB_PT_PUBLIC
                    const bool share_cell_requested = settings.rt_debug_share_cell_ray;
                    if (!probing && !diagnostics && share_cell_requested) {
                        if (const auto shared = shared_cell_reflect.Get(
                                device, *reflect_pipeline_layout, RT_BOUNCE_REFLECT_SHARE_COMP)) {
                            lobe_reflect = shared;
                            lobes.share_cell_ray = true;
                        }
                    }
                    // Keep regular and sharp reflection experiments independent. An unavailable
                    // estimate falls back to full direct evaluation, then to the original pass.
                    if (!probing && !diagnostics && (frame.flags & FlagTextures) &&
                        !share_cell_requested) {
                        if (settings.rt_debug_direct_reflect) {
                            vk::Pipeline regular{};
                            if (settings.rt_debug_rough_estimate) {
                                regular = rough_reflect.Get(device, *reflect_pipeline_layout,
                                                            RT_BOUNCE_REFLECT_ROUGH_COMP);
                                lobes.rough_estimate = bool(regular);
                            }
                            if (!regular) {
                                regular = direct_reflect.Get(device, *reflect_pipeline_layout,
                                                             RT_BOUNCE_REFLECT_DIRECT_COMP);
                            }
                            if (regular) {
                                lobe_reflect = regular;
                                lobes.direct_reflect = true;
                            }
                        }
                        if (settings.rt_debug_direct_sharp) {
                            if (const auto direct = direct_composite.Get(
                                    device, *reflect_final_pipeline_layout,
                                    RT_BOUNCE_REFLECT_FINAL_DIRECT_COMP)) {
                                lobe_composite = direct;
                                lobes.direct_sharp = true;
                            }
                        }
                    }
#endif
                }
            }
        }
        if (!lobe_trace) {
            lobe_reflect = rr_lobe_reflect.Get(device, *reflect_pipeline_layout,
                                              RT_BOUNCE_REFLECT_LOBE_COMP);
            lobe_composite = rr_lobe_composite.Get(device, *reflect_final_pipeline_layout,
                                                  RT_BOUNCE_REFLECT_FINAL_LOBE_COMP);
            if (lobe_reflect && lobe_composite) {
#ifndef BB_PT_PUBLIC
                if (probing) {
                    lobe_trace = rr_lobe_probe_trace.Get(device, *path_pipeline_layout,
                                                        RT_BOUNCE_PATH_LOBE_PROBE_COMP);
                } else {
                    lobe_trace = trace(rr_lobe_trace, RT_BOUNCE_PATH_LOBE_COMP,
                                       rr_lobe_fast_trace, RT_BOUNCE_PATH_LOBE_FAST_COMP);
                }
#else
                lobe_trace = rr_lobe_trace.Get(device, *path_pipeline_layout, RT_BOUNCE_PATH_LOBE_COMP);
#endif
            }
        }
    }
    if (std::exchange(rr_lobe_fast_active, fast_probabilistic_trace) != fast_probabilistic_trace) {
        std::printf("RT path: fast Probabilistic trace %s\n",
                    fast_probabilistic_trace ? "on" : "off");
    }
    if (bool(lobe_trace) != rr_lobe_active || expanded_probabilistic != rr_expanded_active ||
        lobes != lobe_sampling_active) {
        reflect_history_valid = final_history_available = false;
    }
#ifdef BB_SHARC
    // Pick the backend once before any cache work. In shared mode binding 16 holds a
    // different layout until the whole allocation is cleared on return to the original.
    // The cursor position stays valid after leaving the menu. It selects a compatible
    // trace variant and must never disable or clear the lighting cache.
    const bool request_shared = settings.rt_debug_sharc_shared;
    const bool request_early_sharc = request_shared && settings.rt_debug_sharc_early;
    const bool use_sharc = [&] {
        if (!settings.rt_debug_sharc || !path || !options.path_raw ||
            sampling != LightSampling::Standard) {
            return false;
        }
        if (!sampling_supported || path_test || path_close_check) {
            sharc.problem = "Turn off path timing, cost view or diagnostic traces.";
        } else if (!valid_camera) {
            sharc.problem = "Waiting for the scene camera.";
        } else if (!(frame.flags & FlagCache)) {
            sharc.problem = "Radiance cache storage is unavailable.";
        } else if (frame.flags & FlagCacheHold) {
            sharc.problem = "Waiting for the scene to fade in.";
        } else if (settings.rt_debug_solid_moon) {
            sharc.problem = "Turn off Check solid blockers first for moon shadows.";
        } else if (settings.rt_debug_cutout_mask) {
            sharc.problem = "Turn off Skip transparent foliage regions.";
        } else if (!PrepareSharc(cmdbuf, frame, cache_clear || missed_frame || !camera_fits,
                                 request_shared, probing)) {
            sharc.problem = "SHaRC GPU initialization failed. See the run log.";
        } else {
            return true;
        }
        return false;
    }();
    const bool shared_cache = use_sharc && request_shared;
    if (shared_cache != sharc.shared) {
        cache_clear = true;
        reflect_history_valid = final_history_available = false;
        fog_history_valid = fog_air_ran = false;
        frame.flags &= ~(FlagScreen | FlagReflectScreen);
        // The original live-entry counters do not measure SHaRC. Discard mixed intervals.
        cache_stats_frame = 0;
        cache_lifetime = CacheLifetime;
        cache_live_word = static_cast<const u32*>(stats->mapped)[8];
        cache_live_frame = frame.frame;
        std::printf("RT SHaRC: %s\n", shared_cache ? "using shared lighting cache"
                                                  : "restoring original lighting cache");
    }
    sharc.shared = shared_cache;
#else
    constexpr bool shared_cache = false;
#endif
    // Offscreen cells can stay untouched for many frames. Restart their lighting after a
    // scene or cache change so that they cannot retain samples from the old lighting.
    if (options.fog.slow_offscreen_light &&
        (fresh_start || cache_clear || new_area || options.fog.area != fog_options.area)) {
        fog_air_ran = false;
    }
    // The lights' shapes follow all MaxLights slots (`lamp_shape` after `lights[]`).
    cmdbuf.updateBuffer(frame_buffer->buffer, 0, FrameShapes + 48 * count, &frame);
    if (has_glass) {
        // Reproject every frame, including camera turns and subpixel jitter.
        const auto tiles = options.glass_coverage
                               ? options.glass_coverage->Project(frame.view, frame.proj, frame.size,
                                                                 frame.jitter)
                               : Rt::GlassCoverage::Full();
        cmdbuf.updateBuffer(frame_buffer->buffer, sizeof(FrameData), sizeof(tiles), tiles.data());
    }
#ifndef BB_PT_PUBLIC
    // Use the final light slots for this frame. Clear the mode even when skipping the
    // upload so a disabled grid or an empty scene cannot reuse last frame's masks.
    const int grid_mode = settings.rt_debug_lamp_grid.load();
    if (path && valid_camera && (frame.flags & FlagLampLists) && count &&
        (grid_mode == 2 || (grid_mode == 1 && (frame.flags & FlagCache) && !shared_cache))) {
        const auto grid = Rt::LampGrid::Build({frame.inv_view[3], frame.inv_view[7], frame.inv_view[11]},
                                              frame.lights.data(), frame.lamp_shapes.data(), count,
                                              u32(grid_mode), DarkLampK);
        cmdbuf.updateBuffer(frame_buffer->buffer, LampGridOffset, sizeof(grid), &grid);
    } else {
        constexpr std::array<float, 4> disabled{};
        cmdbuf.updateBuffer(frame_buffer->buffer, LampGridOffset, sizeof(disabled), disabled.data());
    }
#endif
    // Albedo learned per mesh: a new area's entries start over.
    if (!entry_albedo_cleared || entry_albedo_generation != options.cache_generation) {
        cmdbuf.fillBuffer(entry_albedo->buffer, 0, VK_WHOLE_SIZE, 0);
        entry_albedo_cleared = true;
        entry_albedo_generation = options.cache_generation;
    }
    if (reflect && !reflect_counts_cleared) {
        cmdbuf.fillBuffer(reflect_counts->buffer, 0, VK_WHOLE_SIZE, 0);
        reflect_counts_cleared = true;
    }
    if (cache_clear && !shared_cache) {
        cmdbuf.fillBuffer(cache_keys->buffer, 0, VK_WHOLE_SIZE, 0);
        cmdbuf.fillBuffer(cache_entries->buffer, 0, VK_WHOLE_SIZE, 0);
    }
    if (fresh_start && eye) {
        // Clear both the startup brightness and the camera state for the new scene.
        cmdbuf.fillBuffer(eye->buffer, 0, 2 * EyeStateBytes, 0);
        automatic_exposure_active = false;
        eye_unmeasured = ~0u;
    }
    // This also orders the radiance cache's clear before its pass, which reads and writes it.
    const vk::MemoryBarrier2 after_update{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
    };
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    const std::array<vk::MemoryBarrier2, 2> start = {after_update, written};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = u32(start.size()),
                             .pMemoryBarriers = start.data()});

    const vk::DescriptorBufferInfo frame_info{frame_buffer->buffer, 0, VK_WHOLE_SIZE};
    // This frame's object motion vectors from the G-buffer (the depth stands in without them).
    // The reflections' history (TEMPORAL) uses them to follow moving characters.
    // BB_RT_REFLECT_OBJECT_MOTION=0 follows the camera alone.
    static const bool follow_objects = [] {
        const char* value = std::getenv("BB_RT_REFLECT_OBJECT_MOTION");
        return !value || value[0] != '0';
    }();
    bool object_motion_valid = false;
    vk::ImageView object_motion_view{};
    if (follow_objects && options.object_motion && options.object_motion->Enabled()) {
        object_motion_view =
            options.object_motion->PrepareRead(cmdbuf, width, height, object_motion_valid);
    }
    const vk::DescriptorImageInfo object_motion_info{
        .imageView = object_motion_valid ? object_motion_view : depth_view,
        .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo albedo_info{.imageView = albedo_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo diffuse_info{.imageView = diffuse_view,
                                               .imageLayout = vk::ImageLayout::eGeneral};
    const auto buffer_info = [](const std::unique_ptr<RtBuffer>& buffer) {
        return vk::DescriptorBufferInfo{buffer->buffer, 0, VK_WHOLE_SIZE};
    };
    const auto buffer_write = [](u32 binding, const vk::DescriptorBufferInfo& info) {
        return vk::WriteDescriptorSet{.dstBinding = binding,
                                      .descriptorCount = 1,
                                      .descriptorType = vk::DescriptorType::eStorageBuffer,
                                      .pBufferInfo = &info};
    };
    const auto image_write = [](u32 binding, vk::DescriptorType type,
                                const vk::DescriptorImageInfo& info) {
        return vk::WriteDescriptorSet{
            .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &info};
    };
    const auto dispatch = [&](vk::Pipeline pipeline, vk::PipelineLayout layout,
                              std::span<const vk::WriteDescriptorSet> writes, PassPush push,
                              u32 w, u32 h) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    };
    // The radiance cache's buffers; without it the stats stand in (never written then).
    const auto cache_keys_info = buffer_info(frame.flags & FlagCache ? cache_keys : stats);
    const auto cache_entries_info = buffer_info(frame.flags & FlagCache ? cache_entries : stats);
    const auto cache_due_info = buffer_info(frame.flags & FlagCache ? cache_due : stats);
    const vk::WriteDescriptorSetAccelerationStructureKHR tlas_info{
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo sun_info{sun ? options.sun_light : no_sun_light->buffer, 0,
                                            VK_WHOLE_SIZE};
    const auto scene_info = buffer_info(scene);
    const auto scene_full_info = buffer_info(scene_full);
    const auto stats_info = buffer_info(stats);
    const auto gi_sky_map_info = buffer_info(sky_map);
    const auto lamp_glow_info = buffer_info(lamp_glow);
    const auto pre_effects_info = effects_known ? buffer_info(pre_effects) : scene_info;
    // Textures at ray hits: the surface table (else any buffer: FlagTextures off) and the
    // albedo array (else the 1x1 one).
    const vk::DescriptorBufferInfo surface_info{
        (frame.flags & FlagTextures) ? options.surface_table : stats->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorImageInfo albedo_array_info{
        .sampler = (frame.flags & FlagTextures) ? options.albedo_sampler : *no_albedo_sampler,
        .imageView = (frame.flags & FlagTextures) ? options.albedo_view : *no_albedo_view,
        .imageLayout = vk::ImageLayout::eGeneral,
    };
    // The alpha test at hits: the alpha table and textures (else any buffer and the 1x1 array:
    // FlagAlphaTest off).
    const vk::DescriptorBufferInfo alpha_info{
        (frame.flags & FlagAlphaTest) ? options.alpha_table : stats->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorImageInfo alpha_array_info{
        .sampler = (frame.flags & FlagAlphaTest) ? options.alpha_sampler : *no_albedo_sampler,
        .imageView = (frame.flags & FlagAlphaTest) ? options.alpha_view : *no_albedo_view,
        .imageLayout = vk::ImageLayout::eGeneral,
    };
    const auto entry_albedo_info = buffer_info(entry_albedo);
    if (!no_albedo_ready) {
        no_albedo_ready = true;
        const vk::ImageMemoryBarrier2 to_clear{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eClear,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = no_albedo_image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_clear});
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        cmdbuf.clearColorImage(no_albedo_image, vk::ImageLayout::eGeneral,
                               vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                               range);
        const vk::ImageMemoryBarrier2 cleared{
            .srcStageMask = vk::PipelineStageFlagBits2::eClear,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = no_albedo_image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &cleared});
    }

    // RT reflections, step 1: before the bounce changes the diffuse light.
    if (measure_material) {
        const RtProfileScope stage{"RT reflect: measure"};
        std::array<vk::DescriptorImageInfo, 5> infos{};
        for (size_t i = 0; i < infos.size(); ++i) {
            infos[i] = {.imageView = material_views[i], .imageLayout = vk::ImageLayout::eGeneral};
        }
        const auto material_info = buffer_info(material);
        const std::array writes = {
            buffer_write(0, frame_info),
            image_write(1, vk::DescriptorType::eSampledImage, depth_info),
            image_write(17, vk::DescriptorType::eSampledImage, infos[0]),
            image_write(18, vk::DescriptorType::eSampledImage, infos[1]),
            image_write(19, vk::DescriptorType::eSampledImage, infos[2]),
            image_write(20, vk::DescriptorType::eSampledImage, infos[3]),
            image_write(21, vk::DescriptorType::eSampledImage, infos[4]),
            buffer_write(22, material_info),
        };
        dispatch(*material_pipeline, *material_pipeline_layout, writes, {}, (width + 15) / 16,
                 (height + 15) / 16);
    }

    // Learned albedo (textures at hits): meshes without a texture, from the G-buffer.
    if ((frame.flags & FlagTextures) && learn_pipeline) {
        const RtProfileScope stage{"RT albedo learning"};
        auto tlas_write = vk::WriteDescriptorSet{
            .pNext = &tlas_info,
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        const std::array writes = {
            buffer_write(0, frame_info),
            image_write(1, vk::DescriptorType::eSampledImage, depth_info),
            image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
            tlas_write,
            buffer_write(10, stats_info),
            buffer_write(29, surface_info),
            image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
            buffer_write(33, alpha_info),
            image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
            buffer_write(35, entry_albedo_info),
        };
        // One thread per 8 x 8 pixels (dispatch() groups 8 x 8 threads).
        dispatch(*learn_pipeline, *learn_pipeline_layout, writes, {}, (width + 7) / 8,
                 (height + 7) / 8);
        if (records >= next_learned_report) {
            next_learned_report = records + 600;
            const u32* st = static_cast<const u32*>(stats->mapped);
            const double n = std::max(st[72], 1u) * 1024.0;
            std::printf("RT albedo: learned for characters' parts without a texture: %u samples, "
                        "mean (%.4f %.4f %.4f)\n",
                        st[72], st[73] / n, st[74] / n, st[75] / n);
        }
    }

    // Radiance cache: drop unused entries, update the others (before the trace reads them).
    if ((frame.flags & FlagCache) && !shared_cache) {
        const RtProfileScope stage{"RT bounce: cache"};
        auto tlas_write = vk::WriteDescriptorSet{
            .pNext = &tlas_info,
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        const std::array writes = {
            buffer_write(0, frame_info),
            image_write(1, vk::DescriptorType::eSampledImage, depth_info),
            image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
            tlas_write,
            buffer_write(8, sun_info),
            buffer_write(9, scene_info),
            buffer_write(10, stats_info),
            buffer_write(15, cache_keys_info),
            buffer_write(16, cache_entries_info),
            buffer_write(24, gi_sky_map_info),
            buffer_write(29, surface_info),
            image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
            buffer_write(33, alpha_info),
            image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
            buffer_write(35, entry_albedo_info),
            buffer_write(58, cache_due_info),
        };
        // The header reset barrier also orders the count clear before the scan.
        const bool count_live = frame.frame % 60 == 0;
        if (count_live) {
            cmdbuf.fillBuffer(cache_due->buffer, CacheDueBytes, sizeof(u32), 0);
        }
        // The due list starts empty (the header: no workgroups, y and z 1, no entries).
        const std::array<u32, 4> due_header{0u, 1u, 1u, 0u};
        cmdbuf.updateBuffer(cache_due->buffer, 0, sizeof(due_header), due_header.data());
        const vk::MemoryBarrier2 due_reset{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &due_reset});
        // The scan over every slot drops entries and lists those due an update; the update
        // pass then runs over the list alone (a lane per slot would leave most lanes idle).
        dispatch(*cache_pipeline, *cache_pipeline_layout, writes, {}, 1024, CacheSlots / 1024);
        if (count_live) {
            // The scan barrier makes the total visible. Publish once even if the indirect
            // update has no work, keeping the controller on its existing schedule.
            dispatch(*cache_pipeline, *cache_pipeline_layout, writes, {.step = {1, 0}}, 1, 1);
        }
        const vk::MemoryBarrier2 due_listed{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
            .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &due_listed});
        const PassPush cache_push{.step = {options.extra_indirect ? 2 : 1, cache_lamp_candidates}};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *cache_update_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *cache_update_pipeline_layout,
                                    0, writes);
        cmdbuf.pushConstants(*cache_update_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(cache_push), &cache_push);
        cmdbuf.dispatchIndirect(cache_due->buffer, 0);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    }

    // Path tracing: pixels -> raw -> accumulated (history) -> filtered -> the diffuse light,
    // instead of the cells' passes below.
    if (path) {
        const vk::DescriptorImageInfo normal_info{.imageView = normal_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo camera_class_info{.imageView = camera_class_view,
                                                        .imageLayout = vk::ImageLayout::eGeneral};
        const auto path_raw_info = buffer_info(path_raw);
        const auto path_spec_info = buffer_info(path_spec_raw);
        const auto path_probe_info = buffer_info(path_probe);
        const auto path_close_info = buffer_info(path_close);
        auto span_or_guide = buffer_info(path_span ? path_span : stats);
        vk::Pipeline guided_trace{};
        const auto path_in = buffer_info(path_history[path_history_index]);
        const auto path_out = buffer_info(path_history[path_history_index ^ 1]);
        const std::array filter_info = {buffer_info(path_filter[0]), buffer_info(path_filter[1])};
        if (lobe_trace) {
            // The reflection passes share this frame's proposals and hit distances.
            guided_trace = lobe_trace;
            span_or_guide = filter_info[0];
            sampling_used = LightSampling::Probabilistic;
            rr_expanded_recorded = expanded_probabilistic;
            lobe_sampling_recorded = lobes;
        }
#ifndef BB_PT_PUBLIC
        const bool half = (frame.flags & FlagHalfBounce) != 0;
        const bool rr_history_fits =
            rr_history_valid && camera_fits && camera_light_fits && !fresh_start && !missed_frame &&
            rr_history_frame + 1 == frame.frame && rr_history_half == half &&
            rr_history_marks == options.mark_revision && rr_history_generation == options.cache_generation;
        rr_history_valid = false;
        const auto& previous_moments = filter_info[frame.frame & 1u];
        const auto& next_moments = filter_info[(frame.frame & 1u) ^ 1u];
        vk::Pipeline update_moments{};
        vk::DescriptorBufferInfo restir_in{}, restir_out{};
        const bool restir_supported = restir && sampling_supported && valid_camera && !path_test;
        const RestirHistory current_restir{
            .marks = options.mark_revision,
            .generation = options.cache_generation,
            .frame = frame.frame,
            .bounces = u32(frame.params[2]),
            .flags = frame.flags & (FlagHalfBounce | FlagSky | FlagSun | FlagScreen | FlagCache |
                                    FlagGiSkyMap | FlagTextures | FlagAlphaTest | FlagLeafThrough |
                                    FlagLeafChain | FlagCloseHits | FlagHiddenLayers |
                                    FlagCoreCharacters | FlagCloseQueue),
            .test = frame.test & (PathTestRejectSelfFloor | PathPreciseOrigins),
            .sky_gain = restir_gain,
            .raw = options.path_raw,
        };
        auto expected_restir = current_restir;
        --expected_restir.frame;
        bool use_restir = false, restir_fits = false;
        const auto prepare_restir = [&](const auto& buffers) {
            const auto code = probing
                ? std::span<const u32>{RT_BOUNCE_PATH_RESTIR_PROBE_COMP}
                : std::span<const u32>{RT_BOUNCE_PATH_RESTIR_COMP};
            const auto trace = restir_trace[probing].Get(device, *path_pipeline_layout, code);
            if (trace) {
                guided_trace = trace;
                restir_in = buffer_info(buffers[frame.frame & 1u]);
                restir_out = buffer_info(buffers[(frame.frame & 1u) ^ 1u]);
                use_restir = true;
                restir_fits = restir_history_valid && restir_history == expected_restir &&
                              camera_fits && camera_light_fits && !fresh_start && !missed_frame &&
                              !cache_clear;
            }
        };
        if (options.path_raw && restir_supported) {
            // RR can borrow the idle built-in history and filter scratch for this trace.
            prepare_restir(path_history);
            if (use_restir) {
                span_or_guide = filter_info[0];
            }
        }
        if (options.path_raw && sampling_supported) {
            if (sample_r2) {
                const auto code = probing ? std::span<const u32>{RT_BOUNCE_PATH_R2_PROBE_COMP}
                                          : std::span<const u32>{RT_BOUNCE_PATH_R2_COMP};
                guided_trace = r2_trace[probing].Get(device, *path_pipeline_layout, code);
                if (guided_trace) {
                    sampling_used = LightSampling::R2;
                }
            } else if (adaptive && valid_camera) {
                const auto code = probing
                    ? std::span<const u32>{RT_BOUNCE_PATH_RR_ADAPTIVE_PROBE_COMP}
                    : std::span<const u32>{RT_BOUNCE_PATH_RR_ADAPTIVE_COMP};
                const auto trace = rr_adaptive_trace[probing].Get(device, *path_pipeline_layout, code);
                const auto update = rr_history_pass.Get(device, *path_temporal_pipeline_layout,
                                                        RT_BOUNCE_SAMPLING_HISTORY_COMP);
                if (trace && update) {
                    // RR skips both built-in filters. Use their idle scratch for the first hit
                    // and history, leaving path_raw and the RR guides untouched.
                    guided_trace = trace;
                    update_moments = update;
                    span_or_guide = path_in;
                    if (rr_history_fits) {
                        sampling_used = LightSampling::Adaptive;
                    }
                }
            }
        }
#endif
#ifdef BB_NRD
        std::array<vk::ImageView, 4> previous_guides{};
        // The ordinary trace and pixel probe leave binding 75 unused. A separate shader
        // variant writes the initial segment there before a deferred close hit can resume.
        if (options.path_nrd && !options.path_raw) {
            const vk::Extent2D extent{width, height};
            if (nrd_pass && (nrd_pass->Extent() != extent || nrd_pass->HalfRate() != half)) {
                RetireNrd();
            }
            if (!sampling_supported) {
                nrd_problem = "NRD-SH is unavailable in this diagnostic mode.";
            } else if (!valid_camera) {
                nrd_problem = "NRD-SH needs a valid scene camera.";
            } else {
                if (!nrd_pass) {
                    nrd_pass = std::make_unique<RtNrdPass>(
                        instance.GetPhysicalDevice(), device, instance.GetAllocator(), extent, half);
                    nrd_guide = RtBuffer::Create(instance, vk::DeviceSize(width) * height * 8, {},
                                                 RtBuffer::Memory::Device);
                }
                if (!nrd_guide) {
                    nrd_problem = "Could not allocate the NRD-SH guide.";
                } else if (nrd_pass->Prepare(cmdbuf)) {
                    // Prepare only allocates or synchronizes here. Apply replaces the previous
                    // guides after this trace and the deferred close hits have finished reading.
                    if (adaptive && !reset_nrd) {
                        guided_trace = nrd_pass->AdaptiveTrace(*path_pipeline_layout, probing,
                                                               frame.frame, previous_guides);
                    }
                    if (!guided_trace) {
                        guided_trace = nrd_pass->Trace(*path_pipeline_layout, probing);
                    }
                    if (guided_trace) {
                        span_or_guide = buffer_info(nrd_guide);
                        if (restir_supported &&
                            ReserveNrdRestir(vk::DeviceSize(half ? (width + 1) / 2 : width) *
                                             height * PathHistoryRecordBytes)) {
                            prepare_restir(nrd_restir_history);
                        }
                    }
                }
                if (!guided_trace && !nrd_problem) {
                    nrd_problem = nrd_pass->Error();
                }
            }
        }
#endif
#ifndef BB_PT_PUBLIC
        // Clear the validity before dispatch so failed or skipped denoising cannot seed reuse.
        restir_history_valid = false;
#endif
#ifdef BB_NRD
        const float nrd_trace_gain = use_restir && !options.path_raw ? restir_gain : 0.0f;
        const bool nrd_sampling_changed = nrd_trace_gain != nrd_restir_gain;
#endif
        // Path-traced specular: the G-buffer gloss and specular colour (the depth stands in
        // when off, as the shader does not read them then) and the specular light target for
        // FINAL (the diffuse stands in; it is never written with the flag off).
        const vk::DescriptorImageInfo path_gloss_info{
            .imageView = path_spec ? material_views[1] : depth_view,
            .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo path_colour_info{
            .imageView = path_spec ? material_views[2] : depth_view,
            .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo path_specular_info{
            .imageView = path_spec ? specular_storage_view : diffuse_view,
            .imageLayout = vk::ImageLayout::eGeneral};
        {
            const RtProfileScope stage{"RT path: trace"};
            auto tlas_write = vk::WriteDescriptorSet{
                .pNext = &tlas_info,
                .dstBinding = 3,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
                tlas_write,
                buffer_write(4, path_raw_info),
                buffer_write(8, sun_info),
                buffer_write(9, scene_info),
                buffer_write(10, stats_info),
                buffer_write(15, cache_keys_info),
                buffer_write(16, cache_entries_info),
                image_write(17, vk::DescriptorType::eSampledImage, normal_info),
                buffer_write(24, gi_sky_map_info),
                buffer_write(29, surface_info),
                image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
                buffer_write(33, alpha_info),
                image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
                buffer_write(35, entry_albedo_info),
                image_write(18, vk::DescriptorType::eSampledImage, path_gloss_info),
                image_write(19, vk::DescriptorType::eSampledImage, path_colour_info),
                buffer_write(38, path_spec_info),
                buffer_write(40, path_probe_info),
                buffer_write(74, path_close_info),
                buffer_write(75, span_or_guide),
                image_write(79, vk::DescriptorType::eSampledImage, camera_class_info),
            };
            PassPush trace_push{.sharp_metal = std::clamp(options.sharp_metal, 0.0f, 1.0f),
                                .wet_gloss = RtTuning::WetGloss};
            if (expanded_probabilistic) {
                trace_push.step[1] = lobes.prioritize_sharp ? 1 : 0;
                trace_push.metal = std::clamp(options.reflect_metal, 0.0f, 1.0f);
            }
#ifndef BB_PT_PUBLIC
            if (expanded_probabilistic) {
                trace_push.step[0] = lobes.roulette ? 1 : 0;
            } else if (use_restir) {
                trace_push.no_history = restir_fits ? 0 : 1;
                trace_push.metal = restir_gain;
            } else if (update_moments && !rr_history_fits) {
                trace_push.no_history = 1;
            }
#endif
            const bool list_close = (frame.flags & FlagCloseQueue) != 0;
            if (list_close) {
                // The close hits' list starts empty (the header: no workgroups, y and z 1, no
                // paths, the most it holds).
                const std::array<u32, 8> close_header{
                    0u, 1u, 1u, 0u, path_close_capacity, path_close_check ? 1u : 0u};
                cmdbuf.updateBuffer(path_close->buffer, 0, sizeof(close_header),
                                    close_header.data());
                const vk::MemoryBarrier2 close_reset{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask =
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &close_reset});
            }
            if (options.path_view == PathViewCost && !path_cost_pipeline &&
                instance.IsShaderSubgroupClockSupported()) {
                // The "Path cost" view's variant, built when the view is first chosen.
                const auto module = CompileSPV(RT_BOUNCE_PATH_COST_COMP, device);
                path_cost_pipeline = Check(device.createComputePipelineUnique(
                    {}, vk::ComputePipelineCreateInfo{
                            .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                      .module = module,
                                      .pName = "main"},
                            .layout = *path_pipeline_layout,
                        }));
                device.destroyShaderModule(module);
                std::printf("RT path: the path cost view's pass built\n");
            }
            // The menu's probe cursor and the hang probe: the trace pass with its probes (the
            // shipped one has none), built when first needed.
#ifdef BB_SHARC
            if (use_sharc) {
                const auto& passes = shared_cache ? sharc.all : sharc.diffuse;
                guided_trace = *passes.query[probing].pipeline;
                if (request_early_sharc) {
                    // Keep the prepared shared cache and baseline query if the experiment fails.
                    auto& early = sharc.early_query[probing];
                    const auto code = probing
                                          ? std::span<const u32>{RT_SHARC_SHARED_EARLY_PROBE_COMP}
                                          : std::span<const u32>{RT_SHARC_SHARED_EARLY_COMP};
                    if (const auto pipeline = early.Get(device, *path_pipeline_layout, code)) {
                        guided_trace = pipeline;
                    }
                }
            }
#endif
#ifndef BB_PT_PUBLIC
            const bool probe_pass = probing || hang_probe;
            if (probe_pass && !path_probe_pipeline && !guided_trace) {
                const auto module = CompileSPV(RT_BOUNCE_PATH_PROBE_COMP, device);
                path_probe_pipeline = Check(device.createComputePipelineUnique(
                    {}, vk::ComputePipelineCreateInfo{
                            .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                      .module = module,
                                      .pName = "main"},
                            .layout = *path_pipeline_layout,
                        }));
                device.destroyShaderModule(module);
                std::printf("RT path: the trace pass with its probes built\n");
            }
#endif
            if (path_span_pipeline) {
                // The timeline's words of this frame start at 0 (the rest add up).
                cmdbuf.fillBuffer(path_span->buffer, 0, 3 * sizeof(u32), 0u);
                const vk::MemoryBarrier2 span_reset{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask =
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &span_reset});
            }
            // At half rate two workgroups share 16 x 8 pixels (FlagHalfBounce).
            const bool half_layout =
                (frame.flags & FlagHalfBounce) != 0 || (path_test & PathTestHalfLayout) != 0;
            {
                const bool cost_view =
                    options.path_view == PathViewCost && path_cost_pipeline;
#ifndef BB_PT_PUBLIC
                // Only the plain RR trace can lend binding 75 to masks. Guided sampling,
                // diagnostics and probes keep their existing pipelines and buffers.
                const bool plain_rr = options.path_raw && sampling == LightSampling::Standard &&
#ifdef BB_SHARC
                                      !use_sharc &&
#endif
                                      sampling_supported && !guided_trace && !probe_pass &&
                                      !path_test && (frame.flags & FlagAlphaTest);
                const bool solid_moon = plain_rr && settings.rt_debug_solid_moon.load() &&
                                        frame.leaf[0] > 0.0f && (frame.flags & FlagSun) &&
                                        (frame.flags & FlagLeafThrough);
                const bool use_masks = plain_rr && settings.rt_debug_cutout_mask.load();
                if (use_masks && PrepareCutouts(cmdbuf, options, alpha_info, alpha_array_info)) {
                    const auto code = solid_moon ? std::span<const u32>{RT_BOUNCE_PATH_CUTOUT_MOON_COMP}
                                                 : std::span<const u32>{RT_BOUNCE_PATH_CUTOUT_COMP};
                    auto& pass = solid_moon ? cutouts->moon_trace : cutouts->trace;
                    guided_trace = pass.Get(device, *path_pipeline_layout, code);
                    if (guided_trace) {
                        span_or_guide = buffer_info(cutouts->masks);
                    }
                }
                if (solid_moon && !guided_trace) {
                    guided_trace = solid_moon_trace.Get(device, *path_pipeline_layout,
                                                        RT_BOUNCE_PATH_SOLID_MOON_COMP);
                }
#ifdef BB_SHARC
                if (use_sharc) {
                    const auto& passes = shared_cache ? sharc.all : sharc.diffuse;
                    if (!shared_cache) {
                        span_or_guide = vk::DescriptorBufferInfo{sharc.storage->buffer, 0,
                                                                 sizeof(SharcHeader)};
                    }
                    {
                        const RtProfileScope update{"RT SHaRC: update"};
                        const bool sparse = !options.extra_indirect && frame.params[2] > 1.0f;
                        const u32 tile = sparse ? 10u : 5u;
                        dispatch(*passes.update.pipeline, *path_pipeline_layout, writes,
                                 {.step = {0, sparse ? 1 : 0}}, (width + tile - 1) / tile,
                                 (height + 4) / 5);
                        if (shared_cache) {
                            // One 8x8 group per 64 requests, with a bounds check on the GPU.
                            static_assert(SharcRequests % 64 == 0);
                            dispatch(*passes.update.pipeline, *path_pipeline_layout, writes,
                                     {.step = {1, 0}}, SharcRequests / 8, 8);
                        }
                    }
                    {
                        const RtProfileScope resolve{"RT SHaRC: resolve"};
                        static_assert(CacheSlots % 256 == 0 && SharedSlots % 256 == 0);
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *passes.resolve.pipeline);
                        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                                    *path_pipeline_layout, 0, writes);
                        cmdbuf.dispatch((shared_cache ? SharedSlots : CacheSlots) / 256, 1, 1);
                        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
                    }
                    sharc.active = true;
                }
#endif
#endif
                const RtProfileScope dispatch_stage{"RT path: trace dispatch"};
                const vk::Pipeline selected =
                    guided_trace                      ? guided_trace
                    : cost_view                       ? *path_cost_pipeline
                    : path_timing_pipeline            ? *path_timing_pipeline
                    : path_span_pipeline              ? *path_span_pipeline
                    : path_variant_pipeline           ? *path_variant_pipeline
#ifndef BB_PT_PUBLIC
                    : probe_pass && path_probe_pipeline ? *path_probe_pipeline
#endif
                                                        : *path_pipeline;
                std::span<const vk::WriteDescriptorSet> trace_writes = writes;
#ifndef BB_PT_PUBLIC
                std::array<vk::WriteDescriptorSet, writes.size() + 4> with_guides;
                if (use_restir) {
                    std::copy(writes.begin(), writes.end(), with_guides.begin());
                    with_guides[writes.size()] = buffer_write(90, restir_in);
                    with_guides[writes.size() + 1] = buffer_write(91, restir_out);
                    trace_writes = std::span{with_guides}.first(writes.size() + 2);
                } else if (update_moments) {
                    std::copy(writes.begin(), writes.end(), with_guides.begin());
                    with_guides[writes.size()] = buffer_write(90, previous_moments);
                    trace_writes = std::span{with_guides}.first(writes.size() + 1);
                }
#endif
#ifdef BB_NRD
                std::array<vk::DescriptorImageInfo, 4> guides;
                if (previous_guides[0]) {
                    std::copy(writes.begin(), writes.end(), with_guides.begin());
                    for (u32 i = 0; i < guides.size(); ++i) {
                        guides[i] = vk::DescriptorImageInfo{.imageView = previous_guides[i],
                                                            .imageLayout = vk::ImageLayout::eGeneral};
                        with_guides[writes.size() + i] =
                            image_write(86 + i, vk::DescriptorType::eSampledImage, guides[i]);
                    }
                    trace_writes = with_guides;
                }
#endif
                const u32 trace_width = half_layout ? (width + 15) / 16 * 16 : width;
                // Full rate always requests plain ray generation. The selected compute trace
                // covers unsupported hardware, diagnostics and insufficient lamp-list space.
                const bool full_main = !half_layout && !probing && !hang_probe &&
                                       (frame.test & diagnostic_tests) == 0;
#ifdef BB_PT_PUBLIC
                constexpr int requested_main = 1;
#else
                const int requested_main = full_main ? 1 : settings.rt_debug_main_pipeline.load();
#endif
                const bool half_main = requested_main != 0 && fast_probabilistic_trace &&
                                       (!expanded_probabilistic || requested_main == 1);
                const bool use_main = lobe_trace && (full_main || half_main) && main_pipelines &&
                                      selected == lobe_trace && trace_writes.data() == writes.data() &&
                                      main_pipelines->Run(instance, cmdbuf, *path_pipeline_layout,
                                                          writes, trace_push, requested_main,
                                                          trace_width, height,
                                                          path_filter[0]->size - lobe_bytes,
                                                          expanded_probabilistic, full_main,
                                                          lobes);
#ifndef BB_PT_PUBLIC
                main_pipeline_used = use_main ? requested_main : 0;
#endif
                if (use_main) {
                    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
                } else {
                    dispatch(selected, *path_pipeline_layout, trace_writes, trace_push,
                             trace_width, height);
                }
            }
            if (path_span_pipeline) {
                const vk::MemoryBarrier2 span_done{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &span_done});
                cmdbuf.copyBuffer(path_span->buffer, path_span_read->buffer,
                                  vk::BufferCopy{0, 0, SpanWords * sizeof(u32)});
                ReportPathSpan();
            }
            if (list_close) {
                // The listed paths, a lane each: they add to their pixels' indirect light.
                const RtProfileScope close_stage{"RT path: close hits"};
                const vk::MemoryBarrier2 close_listed{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
                    .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &close_listed});
                auto close_pass = continuation_close ? continuation_close : *path_close_pipeline;
#ifdef BB_SHARC
                if (shared_cache) {
                    close_pass = *sharc.close.pipeline;
                }
#endif
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, close_pass);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *path_pipeline_layout,
                                            0, writes);
                cmdbuf.pushConstants(*path_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(trace_push), &trace_push);
                cmdbuf.dispatchIndirect(path_close->buffer, 0);
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
                ReportCloseHits(width * height);
            }
            if (path_timing_pipeline) {
                ReportPathTiming();
            }
            if (frame.flags & FlagPathNoise) {
                ReportPathNoise();
            }
        }
#ifndef BB_PT_PUBLIC
        if (update_moments) {
            // Deferred hits have finished filling the raw bounce. Only next frame's proposal
            // reads these moments. The final composite below still consumes the raw light.
            const RtProfileScope stage{"RT path: light sampling history"};
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                buffer_write(4, path_raw_info),
                buffer_write(5, previous_moments),
                buffer_write(6, next_moments),
                image_write(17, vk::DescriptorType::eSampledImage, normal_info),
                buffer_write(37, span_or_guide),
            };
            dispatch(update_moments, *path_temporal_pipeline_layout, writes,
                     {.no_history = rr_history_fits ? 0 : 1}, width, height);
            rr_history_frame = frame.frame;
            rr_history_marks = options.mark_revision;
            rr_history_generation = options.cache_generation;
            rr_history_half = half;
            rr_history_valid = true;
        }
        if (use_restir && options.path_raw) {
            restir_history = current_restir;
            restir_history_valid = true;
            if (restir_fits) {
                sampling_used = LightSampling::RestirGi;
            }
        }
#endif
        if (!options.path_raw) {
            const RtProfileScope stage{"RT path: temporal"};
            bool temporal_fits = path_fits;
#ifdef BB_NRD
            temporal_fits &= !nrd_sampling_changed;
#endif
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                buffer_write(4, path_raw_info),
                buffer_write(5, path_in),
                buffer_write(6, path_out),
                image_write(17, vk::DescriptorType::eSampledImage, normal_info),
                buffer_write(37, filter_info[0]),
                buffer_write(38, path_spec_info),
            };
            dispatch(*path_temporal_pipeline, *path_temporal_pipeline_layout, writes,
                     {.no_history = temporal_fits ? 0 : 1}, width, height);
        }
        if (!options.path_raw) {
            const RtProfileScope stage{"RT path: filter"};
            for (u32 pass = 0; pass < PathFilterPasses; ++pass) {
                const std::array writes = {
                    buffer_write(0, frame_info),
                    image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                    buffer_write(4, filter_info[pass & 1]),
                    buffer_write(5, filter_info[(pass & 1) ^ 1]),
                    image_write(17, vk::DescriptorType::eSampledImage, normal_info),
                };
                dispatch(*path_filter_pipeline, *path_filter_pipeline_layout, writes,
                         {.spacing = s32(1u << pass)}, width, height);
            }
        }
#ifdef BB_NRD
        if (guided_trace && options.path_nrd && !options.path_raw) {
            // The adapter reads the raw indirect signal after all listed hits have finished.
            // Retain built-in lighting for unsupported surfaces and all direct/specular terms.
            static_assert(offsetof(FrameData, inv_view) == 0 && offsetof(FrameData, proj) == 96 &&
                          offsetof(FrameData, prev_view) == 112 && offsetof(FrameData, prev_proj) == 160 &&
                          offsetof(FrameData, size) == 176 && offsetof(FrameData, jitter) == 184 &&
                          offsetof(FrameData, frame) == 240);
            const RtProfileScope stage{"RT path: NRD diffuse SH"};
            nrd_ran = nrd_pass->Apply(cmdbuf, {
                .frame = frame_info,
                .guide = span_or_guide,
                .raw = path_raw_info,
                .filtered = filter_info[PathFilterPasses & 1],
                .depth = depth_view,
                .normals = normal_view,
                .object_motion = object_motion_info.imageView,
                .has_motion = object_motion_valid,
                .view = frame.view,
                .proj = frame.proj,
                .jitter = frame.jitter,
                .prev_view = frame.prev_view,
                .prev_proj = frame.prev_proj,
                .prev_jitter = frame.prev_jitter,
                .frame_index = frame.frame,
                .reset = reset_nrd || nrd_sampling_changed,
                .narrow_prepass = narrow,
                .directional_detail = BbSettings::Get().rt_debug_nrd_detail,
            });
            nrd_mark_revision = options.mark_revision;
            nrd_r2 = sample_r2;
            nrd_adaptive = adaptive;
            nrd_narrow = narrow;
            if (nrd_ran) {
                if (use_restir) {
                    restir_history = current_restir;
                    restir_history_valid = true;
                }
                sampling_used = use_restir && restir_fits ? LightSampling::RestirGi
                                : previous_guides[0]       ? LightSampling::Adaptive
                                : sample_r2                ? LightSampling::R2
                                                           : LightSampling::Standard;
            } else {
                nrd_problem = nrd_pass->Error();
            }
        }
        nrd_restir_gain = nrd_trace_gain;
#endif
        {
            const RtProfileScope stage{"RT path: final"};
            // The light volume (Shader::ParticleLight): the header, then FINAL PATH adds its
            // samples and PARTICLE_VOLUME resolves them into this frame's half. Relit smoke
            // reads it, and so does the fog (its ambient light, the mist sprites' presence).
            const bool particles = particle_grid && particle_volume_pipeline;
            const u32 written_half = particle_half ^ 1u;
            constexpr u64 HeaderBytes = Shader::ParticleLight::HeaderBytes;
            constexpr u64 SamplesOffset = HeaderBytes + 2 * VolumeHalfBytes;
            std::array<float, 3> window{};
            if (particles) {
                // Last frame's particle draws and resolve are done with the header and halves.
                const vk::MemoryBarrier2 reads_done{
                    .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                    vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &reads_done});
                UpdateIndirectHints(cmdbuf, options);
                if (!particle_cleared || options.cache_generation != particle_generation) {
                    cmdbuf.fillBuffer(particle_grid->buffer, 0, VK_WHOLE_SIZE, 0u);
                    particle_cleared = true;
                    particle_generation = options.cache_generation;
                    particle_previous_valid = false;
                }
                // The scene's mean light (a few frames late; logged, to pick the reference).
                auto* st = static_cast<u32*>(stats->mapped);
                if (st[89] > 0) {
                    const float mean = float(double(st[90]) / 64.0 / st[89]);
                    particle_mean = particle_mean < 0.0f ? mean : particle_mean * 0.95f + mean * 0.05f;
                }
                const float reference = std::max(options.particle_reference, 1e-3f);
                const float largest = std::max(options.particle_largest, 1.0f);
                const float light_colour = std::clamp(options.particle_light_colour, 0.0f, 1.0f);
                if (++particle_log_frames >= 600) {
                    particle_log_frames = 0;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT lit sprites: the scene's mean light %.4f (%u samples); "
                                    "reference %.3f (sprites x %.2f at the mean), largest x%.1f, "
                                    "light colour %.2f%s%s\n",
                                    particle_mean, st[89], reference,
                                    std::min(std::max(particle_mean, 0.0f) / reference, largest),
                                    largest, light_colour,
                                    options.light_sprites ? ", unmarked ones lit" : "",
                                    options.particle_debug ? ", debug view" : "");
                    }
                }
                st[89] = st[90] = 0;
                // The window: the camera's cell, 48 cells either side, 12 below, 20 above.
                const std::array<float, 3> eye{frame.inv_view[3], frame.inv_view[7],
                                               frame.inv_view[11]};
                const std::array<float, 3> below{48.0f, 12.0f, 48.0f};
                for (u32 i = 0; i < 3; ++i) {
                    window[i] = std::floor(eye[i] / VolumeCellSize) - below[i];
                }
                // Relit smoke takes the fog's light from last frame's froxels when the fog
                // ran then with the grid this frame's picture and settings give. Otherwise
                // the froxel count is 0 and the light volume alone lights it.
                const FogGrid fog_froxel_grid =
                    FogGridFor(u32(frame.size[0]), u32(frame.size[1]), options.fog.quality);
                const u32 fog_tile = fog_froxel_grid.tile;
                const std::array<u32, 3>& fog_now = fog_froxel_grid.size;
                const u64 fog_count = u64(fog_now[0]) * fog_now[1] * fog_now[2];
                const bool fog_lights = options.fog.on && fog_applied_frame &&
                                        fog_history_valid && fog_light &&
                                        fog_now == fog_grid && fog_count <= FroxelMarkCapacity;
                const u64 fog_address = fog_lights ? fog_light->address : 0;
                const auto inverse = [](float c) { return 1.0f / std::clamp(c, 0.05f, 1.0f); };
                // The mist marks' fog amounts by slot (their mark index).
                std::array<float, Shader::ParticleLight::MistSlots> mist_amounts{};
                const auto& mists = sprite_marks.Mists();
                for (size_t i = 0; i < std::min(mists.size(), mist_amounts.size()); ++i) {
                    mist_amounts[i] = std::clamp(mists[i].amount, 0.0f, RtSpriteMarks::MaxAmount);
                }
                struct {
                    std::array<u32, 4> dims;
                    std::array<float, 4> window, scales;
                    std::array<float, 12> inv_view;
                    std::array<float, 4> proj, screen, previous, fog_feed;
                    std::array<u32, 4> probe;
                    std::array<float, Shader::ParticleLight::MistSlots> mist_amounts;
                    std::array<float, 4> froxel_grid;
                    std::array<u32, 4> froxel_light;
                    std::array<float, 4> fog_inverse_colour;
                } header{{VolumeCells[0], VolumeCells[1], VolumeCells[2], written_half},
                         {window[0], window[1], window[2], VolumeCellSize},
                         {1.0f / reference, largest, light_colour, 0.0f},
                         frame.inv_view,
                         frame.proj,
                         {frame.size[0], frame.size[1], frame.jitter[0], frame.jitter[1]},
                         {particle_previous[0], particle_previous[1], particle_previous[2],
                          particle_previous_valid ? 1.0f : 0.0f},
                         {FogShapeActive(options.fog) ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f},
                         {probing ? u32(frame.scene_jitter[2]) : ~0u,
                          probing ? u32(frame.scene_jitter[3]) : ~0u, u32(stats->address),
                          u32(stats->address >> 32)},
                         mist_amounts,
                         {float(fog_tile), float(fog_now[2]), FogNear,
                          std::max(options.fog.distance, FogNear * 4.0f)},
                         {u32(fog_address), u32(fog_address >> 32),
                          fog_lights ? u32(fog_count) : 0u, 0u},
                         {inverse(options.fog.colour[0]), inverse(options.fog.colour[1]),
                          inverse(options.fog.colour[2]), 0.0f}};
                {
                    using Shader::ParticleLight;
                    using Header = decltype(header);
                    static_assert(offsetof(Header, dims) == ParticleLight::DimsOffset);
                    static_assert(offsetof(Header, window) == ParticleLight::WindowOffset);
                    static_assert(offsetof(Header, scales) == ParticleLight::ScalesOffset);
                    static_assert(offsetof(Header, inv_view) == ParticleLight::InvViewOffset);
                    static_assert(offsetof(Header, proj) == ParticleLight::ProjOffset);
                    static_assert(offsetof(Header, screen) == ParticleLight::ScreenOffset);
                    static_assert(offsetof(Header, previous) == ParticleLight::PreviousOffset);
                    static_assert(offsetof(Header, fog_feed) == ParticleLight::FogFeedOffset);
                    static_assert(offsetof(Header, probe) == ParticleLight::ProbeOffset);
                    static_assert(offsetof(Header, mist_amounts) ==
                                  ParticleLight::MistAmountsOffset);
                    static_assert(offsetof(Header, froxel_grid) ==
                                  ParticleLight::FroxelGridOffset);
                    static_assert(offsetof(Header, froxel_light) ==
                                  ParticleLight::FroxelLightOffset);
                    static_assert(offsetof(Header, fog_inverse_colour) ==
                                  ParticleLight::FogColourOffset);
                }
                // The smoke probe (the particle shaders' epilogue; ParticleLight's probe
                // words): the sprite textures drawn at the probed pixel go to the menu every
                // frame for the texture marks, and the last fragment there is logged every
                // half second.
                {
                    using Shader::ParticleLight;
                    using Kind = RtSpriteMarks::Kind;
                    const u32 fragments = st[ParticleLight::ProbeCountWord];
                    const u32 param = st[ParticleLight::ProbeParamWord];
                    const u32 slot = param >> ParticleLight::SlotShift & ParticleLight::SlotMask;
                    const SpriteTexture texture =
                        probing && fragments > 0 ? SpriteTextureOfSlot(slot) : SpriteTexture{};
                    if (!probing) {
                        probed_sprites.clear();
                    }
                    PublishProbedSprites(st, texture);
                    if (probing && fragments > 0 && ++smoke_probe_frames >= 30) {
                        smoke_probe_frames = 0;
                        const auto colour = [&](u32 i) {
                            return std::bit_cast<float>(st[ParticleLight::ProbeColourWord + i]);
                        };
                        const u32 mode = param & ParticleLight::ModeMask;
                        const bool inside = st[ParticleLight::ProbeInsideWord] != 0;
                        const Kind kind = sprite_marks.KindOf(texture.key);
                        const char* verdict = "not lit: the game's sprite";
                        if (mode & ParticleLight::ModeRelit) {
                            verdict = kind == Kind::Relit ? "relit: the game's sprite x the light "
                                                            "around it"
                                      : kind == Kind::Mist || kind == Kind::Hint
                                          ? "lit mist sprite: the game's sprite x the light around it"
                                      : kind == Kind::Lit
                                          ? "lit by its mark: the game's sprite x the light around it"
                                          : "lit, unmarked: the game's sprite x the light around it";
                        } else if (mode & ParticleLight::ModeMist) {
                            verdict = inside ? "mist: the fog takes it"
                                             : "mist, outside the fog's window";
                        } else if (kind == Kind::Kept) {
                            verdict = "kept: the game's sprite";
                        }
                        std::printf(
                            "RT smoke probe: pixel (%u %u): %u fragments this frame; the last: "
                            "colour (%.3f %.3f %.3f) alpha %.3f; %s%s%s; texture %016llx "
                            "(%u x %u, slot %u)\n",
                            u32(frame.scene_jitter[2]), u32(frame.scene_jitter[3]), fragments,
                            colour(0), colour(1), colour(2), colour(3), verdict,
                            (mode & ParticleLight::ModeSplat) ? ", feeds the fog" : "",
                            (mode & ParticleLight::ModeInvisible) ? ", hidden" : "",
                            static_cast<unsigned long long>(texture.key), texture.width,
                            texture.height, slot);
                        // What lit a relit fragment there (the epilogue's ProbeLight).
                        if (mode & ParticleLight::ModeRelit) {
                            const auto lit = [&](u32 i) {
                                return std::bit_cast<float>(st[ParticleLight::ProbeLightWord + i]);
                            };
                            std::printf(
                                "  relit by: the fog's light (%.4f %.4f %.4f) for a share of "
                                "%.2f (%s), the light volume's (%.4f %.4f %.4f), sure %.2f; "
                                "reference %.3f, %.1f m away\n",
                                lit(0), lit(1), lit(2), lit(3),
                                fog_lights ? "last frame's froxels" : "no froxels to read",
                                lit(4), lit(5), lit(6), lit(7), reference, lit(8));
                        }
                        for (u32 w = ParticleLight::ProbeCountWord;
                             w <= ParticleLight::ProbeInsideWord; ++w) {
                            st[w] = 0;
                        }
                        for (u32 w = 0; w < ParticleLight::ProbeLightWords; ++w) {
                            st[ParticleLight::ProbeLightWord + w] = 0;
                        }
                    }
                    // The menu's request on a texture (BbSettings::SpriteAction).
                    auto& settings = BbSettings::Get();
                    const int action = settings.rt_sprite_mark_action.exchange(
                        BbSettings::SpriteActionNone);
                    const u64 target = settings.rt_sprite_mark_target.load();
                    // The texture to mark can be any in the menu's list (probed_sprites), not
                    // only the last drawn; its size comes from there.
                    const auto listed = std::ranges::find(
                        probed_sprites, target,
                        [](const ProbedSprite& p) { return p.texture.key; });
                    const SpriteTexture probed =
                        listed != probed_sprites.end() ? listed->texture : SpriteTexture{};
                    // The target as the hover list or the list of recent bursts has it.
                    const auto listed_or_burst = [&] {
                        const std::span lately = sprite_bursts.Lately();
                        const auto burst = std::ranges::find(
                            lately, target,
                            [](const RtSpriteBursts::Seen& seen) { return seen.texture.key; });
                        return probed.key == 0 && burst != lately.end()
                                   ? SpriteTexture{target, burst->texture.width,
                                                   burst->texture.height}
                                   : probed;
                    };
                    // A texture losing its mist hint mark: the levels learned so far came
                    // from its sprites too (they are kept per tile, not per texture), so all
                    // are dropped. The hints still marked teach theirs again as they are drawn.
                    if ((action == BbSettings::SpriteActionMist ||
                         action == BbSettings::SpriteActionRelit ||
                         action == BbSettings::SpriteActionLit ||
                         action == BbSettings::SpriteActionKept ||
                         action == BbSettings::SpriteActionUnmark ||
                         action == BbSettings::SpriteActionLight ||
                         action == BbSettings::SpriteActionLightPlace) &&
                        sprite_marks.KindOf(target) == Kind::Hint) {
                        mist_levels.Forget();
                        hint_read_area = 0;
                        std::printf("RT fog: a mist hint mark removed; the levels learned from "
                                    "the hints are dropped\n");
                    }
                    switch (action) {
                    case BbSettings::SpriteActionHide:
                        if (probed.key) {
                            sprite_marks.MarkHidden(target, true, probed.width, probed.height);
                        }
                        break;
                    case BbSettings::SpriteActionShow:
                        sprite_marks.MarkHidden(target, false, 0, 0);
                        break;
                    case BbSettings::SpriteActionMist:
                        sprite_marks.Mark(Kind::Mist, target, probed.width, probed.height);
                        break;
                    case BbSettings::SpriteActionRelit:
                        sprite_marks.Mark(Kind::Relit, target, probed.width, probed.height);
                        break;
                    case BbSettings::SpriteActionHint:
                        sprite_marks.Mark(Kind::Hint, target, probed.width, probed.height);
                        break;
                    case BbSettings::SpriteActionLit:
                    case BbSettings::SpriteActionKept: {
                        const SpriteTexture marked = listed_or_burst();
                        sprite_marks.Mark(action == BbSettings::SpriteActionLit ? Kind::Lit
                                                                                : Kind::Kept,
                                          target, marked.width, marked.height);
                        break;
                    }
                    case BbSettings::SpriteActionUnmark:
                        sprite_marks.Mark(Kind::None, target, 0, 0);
                        break;
                    case BbSettings::SpriteActionBursts: {
                        const SpriteTexture marked = listed_or_burst();
                        sprite_marks.MarkBursts(target, true, marked.width, marked.height);
                        break;
                    }
                    case BbSettings::SpriteActionBurstsOff:
                        sprite_marks.MarkBursts(target, false, 0, 0);
                        break;
                    case BbSettings::SpriteActionLight:
                    case BbSettings::SpriteActionLightPlace: {
                        // Use the probed fragment's colour if it belongs to this texture.
                        std::array<float, 3> tint{};
                        if (probing && fragments > 0 && texture.key == target) {
                            for (u32 c = 0; c < 3; ++c) {
                                tint[c] = std::bit_cast<float>(
                                    st[ParticleLight::ProbeColourWord + c]);
                            }
                        }
                        MarkSpriteLight(probed.key != 0 ? probed : SpriteTexture{target, 0, 0},
                                        action == BbSettings::SpriteActionLightPlace,
                                        options.fog.area, tint);
                        break;
                    }
                    case BbSettings::SpriteActionLightPlaceOff:
                        UnmarkSpriteLightPlace(target, options.fog.area);
                        break;
                    case BbSettings::SpriteActionLightRemove:
                        sprite_marks.RemoveLight(u32(target));
                        break;
                    case BbSettings::SpriteActionLightEdit:
                    case BbSettings::SpriteActionLightEditSave:
                        sprite_marks.SetLight(
                            u32(target), settings.rt_sprite_light_edit[0],
                            settings.rt_sprite_light_edit[1],
                            {settings.rt_sprite_light_edit[2], settings.rt_sprite_light_edit[3],
                             settings.rt_sprite_light_edit[4]},
                            settings.rt_sprite_light_edit[5],
                            action == BbSettings::SpriteActionLightEditSave);
                        break;
                    case BbSettings::SpriteActionAmount:
                    case BbSettings::SpriteActionAmountSave:
                        sprite_marks.SetAmount(target, settings.rt_sprite_mark_amount,
                                               action == BbSettings::SpriteActionAmountSave);
                        break;
                    default:
                        break;
                    }
                }
                static_assert(sizeof(header) == HeaderBytes);
                cmdbuf.updateBuffer(particle_grid->buffer, 0, sizeof(header), &header);
                const vk::MemoryBarrier2 header_written{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                         .pMemoryBarriers = &header_written});
            }
            const auto volume_info = [&](u64 offset, u64 range) {
                return particles ? vk::DescriptorBufferInfo{particle_grid->buffer, offset, range}
                                 : vk::DescriptorBufferInfo{stats->buffer, 0, VK_WHOLE_SIZE};
            };
            const auto header_info = volume_info(0, HeaderBytes);
            const auto samples_info = volume_info(SamplesOffset, VolumeHalfBytes);
            const auto scene_light_info =
                volume_info(SceneLightCountersOffset, SceneLightCountersBytes);
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                buffer_write(4, options.path_raw ? path_raw_info
                                                 : filter_info[PathFilterPasses & 1]),
                buffer_write(5, path_out),
                image_write(7, vk::DescriptorType::eStorageImage, diffuse_info),
                buffer_write(10, stats_info),
                image_write(23, vk::DescriptorType::eStorageImage, path_specular_info),
                buffer_write(38, path_spec_info),
                buffer_write(43, header_info),
                buffer_write(46, samples_info),
                buffer_write(49, scene_light_info),
            };
            // The path cost view passes as 0: the PATH_COST trace already wrote the cost as
            // the light.
            dispatch(*path_final_pipeline, *path_final_pipeline_layout, writes,
                     {.no_history = options.path_raw ? 1 : 0,
                      .particle_grid = particles ? 1 : 0,
                      .path_view = options.path_view == PathViewCost
                                       ? 0
                                       : s32(std::min(options.path_view, 4u))},
                     width, height);
            if (particles) {
                const RtProfileScope volume_stage{"RT smoke and mist: light volume"};
                const auto before_info =
                    volume_info(HeaderBytes + particle_half * VolumeHalfBytes, VolumeHalfBytes);
                const auto after_info =
                    volume_info(HeaderBytes + written_half * VolumeHalfBytes, VolumeHalfBytes);
                // Named locals: buffer_write keeps a pointer to its info, and temporaries here
                // would leave dangling pointers by the push.
                const auto presence_info = [&](u32 half) {
                    return volume_info(PresenceHalvesOffset + half * PresenceHalfBytes,
                                       PresenceHalfBytes);
                };
                const auto presence_before_info = presence_info(particle_half);
                const auto presence_after_info = presence_info(written_half);
                const auto presence_samples_info =
                    volume_info(PresenceSamplesOffset, VolumeHalfBytes);
                const std::array volume_writes = {
                    buffer_write(43, header_info),
                    buffer_write(44, before_info),
                    buffer_write(45, after_info),
                    buffer_write(46, samples_info),
                    buffer_write(10, stats_info),
                    buffer_write(49, scene_light_info),
                    buffer_write(51, presence_before_info),
                    buffer_write(52, presence_after_info),
                    buffer_write(53, presence_samples_info),
                };
                dispatch(*particle_volume_pipeline, *particle_volume_pipeline_layout,
                         volume_writes, {}, VolumeCells[0] * VolumeCells[1], VolumeCells[2]);
                ++particle_resolves; // FOG_SHAPE's history: one resolve between its runs
                // The particle draws read the volume in their fragment shaders.
                const vk::MemoryBarrier2 volume_written{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                         .pMemoryBarriers = &volume_written});
                particle_half = written_half;
                particle_previous = window;
                particle_previous_valid = true;
            }
            particle_ready = particles;
            light_sprites = options.light_sprites;
            particle_debug = options.particle_debug;
            particle_probing = probing;
            fog_sprites_splat = options.fog.on && options.fog.source != 0;
            fog_relit_splat = FogRelitActive(options.fog);
            SetGameFogScale(options.fog.on ? options.fog.game : 1.0f);
        }
    }
    // Debug: the textures' albedo against the game's (after FINAL: it replaces the diffuse light).
    if (options.albedo_debug && (frame.flags & FlagTextures) && albedo_debug_pipeline) {
        const RtProfileScope stage{"RT albedo debug"};
        auto tlas_write = vk::WriteDescriptorSet{
            .pNext = &tlas_info,
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        const std::array writes = {
            buffer_write(0, frame_info),
            image_write(1, vk::DescriptorType::eSampledImage, depth_info),
            image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
            tlas_write,
            image_write(7, vk::DescriptorType::eStorageImage, diffuse_info),
            buffer_write(10, stats_info),
            buffer_write(29, surface_info),
            image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
            buffer_write(33, alpha_info),
            image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
            buffer_write(35, entry_albedo_info),
        };
        dispatch(*albedo_debug_pipeline, *albedo_debug_pipeline_layout, writes, {}, width,
                 height);
    }
    // Keep the inputs used by fog even when reflection tracing is off or unavailable.
    // Replace the lists each frame so fog never inherits a previous water pass's images.
    const bool keep_water = reflect && options.water && WaterSurface();
    if (options.fog.on || keep_water) {
        late.buffers = {{0, frame_info},       {8, sun_info},           {10, stats_info},
                        {15, cache_keys_info}, {16, cache_entries_info}, {24, gi_sky_map_info},
                        {29, surface_info},    {33, alpha_info}};
        late.samplers = {{30, albedo_array_info}, {34, alpha_array_info}};
        late.images = {{1, depth_id, depth_format, Aspect::eDepth, false}};
        late.tlas = tlas;
        late.reflect_bounces = options.reflect_bounces;
#ifdef BB_SHARC
        late.shared_cache = shared_cache;
#endif
        late.eye = {frame.inv_view[3], frame.inv_view[7], frame.inv_view[11]};
        late.look = {frame.inv_view[2], frame.inv_view[10]};
        late.look_up = frame.inv_view[6];
        late.probe = {s32(frame.scene_jitter[2]), s32(frame.scene_jitter[3])};
    }

    // RT reflections: trace -> temporal -> blur -> into the specular light.
    if (reflect) {
        const RtProfileScope stage{"RT reflect"};
        const bool reflect_fits = reflect_history_valid && camera_fits;
        std::array<vk::DescriptorImageInfo, 3> infos{};
        for (size_t i = 0; i < infos.size(); ++i) {
            infos[i] = {.imageView = material_views[i], .imageLayout = vk::ImageLayout::eGeneral};
        }
        const vk::DescriptorImageInfo specular_info{.imageView = specular_storage_view,
                                                    .imageLayout = vk::ImageLayout::eGeneral};
        const auto material_info = buffer_info(material);
        const auto reflect_raw_info = buffer_info(reflect_raw);
        auto reflect_hit_info = buffer_info(reflect_hit);
        auto cell_trace = *reflect_pipeline;
        auto cell_composite = *reflect_final_pipeline;
        if (lobe_trace) {
            cell_trace = lobe_reflect;
            cell_composite = lobe_composite;
            reflect_hit_info = buffer_info(path_filter[0]);
        }
#ifdef BB_SHARC
        if (shared_cache) {
            cell_trace = *sharc.cell.pipeline;
            cell_composite = *sharc.composite.pipeline;
        }
#endif
#ifdef BB_NRD
        const bool guided_reflections =
            nrd_ran && BbSettings::Get().rt_debug_nrd_reflections &&
            PrepareNrdReflections(cmdbuf, {half_width, half_height}, cell_trace, cell_composite);
        if (guided_reflections) {
            reflect_hit_info = buffer_info(nrd_reflection_hits);
        }
#endif
        const vk::DescriptorImageInfo spec_hit_info{.imageView = *spec_hit_view,
                                                    .imageLayout = vk::ImageLayout::eGeneral};
        const auto pane_cells_info = buffer_info(pane_cells);
        const auto reflect_counts_info = buffer_info(reflect_counts);
        const auto sky_map_info = buffer_info(sky_map);
        const auto reflect_scratch_info = buffer_info(reflect_scratch);
        const auto reflect_in = buffer_info(reflect_history[reflect_history_index]);
        const auto reflect_out = buffer_info(reflect_history[reflect_history_index ^ 1]);
        {
            auto tlas_write = vk::WriteDescriptorSet{
                .pNext = &tlas_info,
                .dstBinding = 3,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
                tlas_write,
                buffer_write(4, reflect_raw_info),
                buffer_write(8, sun_info),
                buffer_write(9, scene_info),
                buffer_write(10, stats_info),
                buffer_write(15, cache_keys_info),
                buffer_write(16, cache_entries_info),
                image_write(17, vk::DescriptorType::eSampledImage, infos[0]),
                image_write(18, vk::DescriptorType::eSampledImage, infos[1]),
                image_write(19, vk::DescriptorType::eSampledImage, infos[2]),
                buffer_write(22, material_info),
                buffer_write(24, sky_map_info),
                buffer_write(29, surface_info),
                image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
            buffer_write(33, alpha_info),
            image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
            buffer_write(35, entry_albedo_info),
                buffer_write(36, reflect_counts_info),
                buffer_write(31, lamp_glow_info),
                buffer_write(39, pane_cells_info),
                buffer_write(72, reflect_hit_info),
            };
            const auto rays =
                BbSettings::ReflectRaysByTier(s32(options.reflect_rays), options.extra_rough);
            PassPush push{.step = {0, 0},
                          .glass_reflect = std::clamp(options.glass_reflect, 0.0f, 4.0f),
                          .glass_clear = std::clamp(options.glass_clear, 0.0f, 1.0f),
                          .mirror_f0 = std::clamp(options.mirror_reflect, 0.0f, 1.0f),
                          .glass_refraction = std::clamp(options.glass_refraction, 0.0f, 1.0f),
                          .reflect_bounces = s32(std::clamp(options.reflect_bounces, 1u, 4u)),
                          .reflect_rays_glossy = rays.glossy,
                          .reflect_rays_mid = rays.mid,
                          .reflect_rays_rough = rays.rough,
                          .sharp_metal = std::clamp(options.sharp_metal, 0.0f, 1.0f),
                          .wet_gloss = RtTuning::WetGloss};
            // Select one backend for the entire pair. Probes and other sampling modes
            // retain the compute pipeline and its original data layout.
            const u32 pixel_width = (frame.flags & FlagHalfBounce) ? half_width : width;
#ifndef BB_PT_PUBLIC
            const int requested = settings.rt_debug_reflection_pipeline.load();
            const bool can_trace = requested != 0 && reflection_pipelines && lobe_trace &&
                                   cell_trace == lobe_reflect && !probing && !hang_probe &&
                                   !expanded_probabilistic;
            const auto* raygen = can_trace
                                     ? reflection_pipelines->Get(instance, requested, pixel_width, height)
                                     : nullptr;
            reflection_pipeline_used = raygen ? requested : 0;
#endif
            const auto trace = [&](u32 w, u32 h) {
#ifndef BB_PT_PUBLIC
                if (raygen) {
                    reflection_pipelines->Trace(cmdbuf, *raygen, writes, push, w, h);
                    return;
                }
#endif
                dispatch(cell_trace, *reflect_pipeline_layout, writes, push, w, h);
            };
            {
                const RtProfileScope part{"RT reflect: trace (cells)"};
                trace(half_width, half_height);
            }
            if (lobe_trace) {
                const RtProfileScope part{"RT reflect: trace (pixels)"};
                push.step[0] = 1;
                trace(pixel_width, height);
            }
        }
#ifdef BB_NRD
        if (guided_reflections) {
            // Read the raw cells before the built-in blur reuses them. Keep the built-in history
            // warm for excluded surfaces, a failed dispatch and switching back during play.
            const RtProfileScope part{"RT reflect: NRD specular SH"};
            nrd_reflections_ran = nrd_reflections->Apply(cmdbuf, {
                .frame = frame_info,
                .guide = reflect_hit_info,
                .raw = reflect_raw_info,
                .filtered = reflect_hit_info,
                .depth = depth_view,
                .normals = normal_view,
                .object_motion = object_motion_info.imageView,
                .has_motion = object_motion_valid,
                .view = frame.view,
                .proj = frame.proj,
                .jitter = frame.jitter,
                .prev_view = frame.prev_view,
                .prev_proj = frame.prev_proj,
                .prev_jitter = frame.prev_jitter,
                .frame_index = frame.frame,
                .reset = !reflect_fits || fresh_start || missed_frame ||
                         nrd_reflection_revision != options.mark_revision,
                .scene_extent = {width, height},
            });
            nrd_reflection_revision = options.mark_revision;
            if (!nrd_reflections_ran) {
                nrd_problem = nrd_reflections->Error();
                cell_composite = *reflect_final_pipeline;
            }
        }
#endif
        {
            const RtProfileScope part{"RT reflect: temporal + filter"};
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                buffer_write(4, reflect_raw_info),
                buffer_write(5, reflect_in),
                buffer_write(6, reflect_out),
                buffer_write(22, material_info),
                image_write(71, vk::DescriptorType::eSampledImage, object_motion_info),
            };
            dispatch(*temporal_pipeline, *temporal_pipeline_layout, writes,
                     {.no_history = (reflect_fits ? 0 : 1) | (object_motion_valid ? 4 : 0)},
                     half_width, half_height);
        }
        {
            const RtProfileScope part{"RT reflect: temporal + filter"};
            const std::array writes = {buffer_write(0, frame_info), buffer_write(4, reflect_out),
                                       buffer_write(5, reflect_scratch_info)};
            dispatch(*blur_pipeline, *blur_pipeline_layout, writes,
                     {.step = {1, 0}, .spacing = 1}, half_width, half_height);
        }
        {
            const RtProfileScope part{"RT reflect: temporal + filter"};
            const std::array writes = {buffer_write(0, frame_info),
                                       buffer_write(4, reflect_scratch_info),
                                       buffer_write(5, reflect_raw_info)};
            dispatch(*blur_pipeline, *blur_pipeline_layout, writes,
                     {.step = {0, 1}, .spacing = 1}, half_width, half_height);
        }
        {
            const RtProfileScope part{"RT reflect: final (sharp rays, water, glass)"};
            // The specular hit distance is written whole, so it starts from undefined whoever
            // read last frame's.
            const vk::ImageMemoryBarrier2 spec_hit_begin{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(spec_hit),
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &spec_hit_begin});
            // Probabilistic reflections store an extra word per pixel for history validation.
            const vk::DeviceSize final_history_stride = lobe_trace ? 12 : 8;
            const vk::DeviceSize final_history_bytes =
                vk::DeviceSize(width) * height * final_history_stride;
            const bool final_history_fits = final_history_available && camera_fits &&
                                            !fresh_start && reflect_final_history[0] &&
                                            reflect_final_history[0]->size >= final_history_bytes;
            const bool filter_final = options.stable_reflections &&
                                      ReserveFinalReflectionHistory(final_history_bytes);
            const auto final_history_in =
                filter_final ? buffer_info(reflect_final_history[reflect_history_index])
                             : reflect_in;
            const auto final_history_out =
                filter_final ? buffer_info(reflect_final_history[reflect_history_index ^ 1])
                             : reflect_out;
            const std::array writes = {
                buffer_write(0, frame_info),
                image_write(1, vk::DescriptorType::eSampledImage, depth_info),
                buffer_write(4, reflect_raw_info),
                image_write(7, vk::DescriptorType::eStorageImage, diffuse_info),
                image_write(17, vk::DescriptorType::eSampledImage, infos[0]),
                image_write(18, vk::DescriptorType::eSampledImage, infos[1]),
                image_write(19, vk::DescriptorType::eSampledImage, infos[2]),
                buffer_write(22, material_info),
                image_write(23, vk::DescriptorType::eStorageImage, specular_info),
                vk::WriteDescriptorSet{.pNext = &tlas_info,
                                       .dstBinding = 3,
                                       .descriptorCount = 1,
                                       .descriptorType =
                                           vk::DescriptorType::eAccelerationStructureKHR},
                image_write(2, vk::DescriptorType::eSampledImage, albedo_info),
                buffer_write(8, sun_info),
                buffer_write(9, scene_info),
                buffer_write(10, stats_info),
                buffer_write(15, cache_keys_info),
                buffer_write(16, cache_entries_info),
                buffer_write(24, sky_map_info),
                buffer_write(27, scene_full_info),
                buffer_write(29, surface_info),
                image_write(30, vk::DescriptorType::eCombinedImageSampler, albedo_array_info),
            buffer_write(33, alpha_info),
            image_write(34, vk::DescriptorType::eCombinedImageSampler, alpha_array_info),
            buffer_write(35, entry_albedo_info),
                buffer_write(31, lamp_glow_info),
                buffer_write(32, pre_effects_info),
                buffer_write(36, reflect_counts_info),
                buffer_write(39, pane_cells_info),
                buffer_write(72, reflect_hit_info),
                image_write(73, vk::DescriptorType::eStorageImage, spec_hit_info),
                image_write(71, vk::DescriptorType::eSampledImage, object_motion_info),
                buffer_write(83, final_history_in),
                buffer_write(84, final_history_out),
            };
            dispatch(cell_composite, *reflect_final_pipeline_layout, writes,
                     {.spacing = s32(filter_final),
                      .no_history = (final_history_fits ? 0 : 1) | (object_motion_valid ? 4 : 0),
                      .metal = std::clamp(options.reflect_metal, 0.0f, 1.0f),
                      .glass_reflect = std::clamp(options.glass_reflect, 0.0f, 4.0f),
                      .glass_clear = std::clamp(options.glass_clear, 0.0f, 1.0f),
                      .mirror_f0 = std::clamp(options.mirror_reflect, 0.0f, 1.0f),
                      .glass_refraction = std::clamp(options.glass_refraction, 0.0f, 1.0f),
                      .reflect_bounces = s32(std::clamp(options.reflect_bounces, 1u, 4u)),
                      .glass_grime = std::clamp(options.glass_grime, 0.0f, 2.0f),
                      .sharp_metal = std::clamp(options.sharp_metal, 0.0f, 1.0f),
                      .wet_gloss = RtTuning::WetGloss},
                     width, height);
            reflect_final_history_valid = filter_final;
            // DLSS reads the specular hit distance at the upscale (dispatch's barrier covers
            // the compute passes between only).
            const vk::MemoryBarrier2 spec_hit_end{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask =
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &spec_hit_end});
            spec_hit_written = true;
            if (keep_water) {
                // Water additionally reads the reflection pass and the G-buffer. The game
                // reuses the albedo target before the water draws, so keep a separate copy.
                late.buffers.insert(late.buffers.end(), {
                    {4, reflect_raw_info}, {9, scene_info}, {22, material_info},
                    {27, scene_full_info}, {31, lamp_glow_info}, {35, entry_albedo_info},
                    {36, reflect_counts_info}, {39, pane_cells_info},
                });
                late.images.insert(late.images.end(), {
                    {7, diffuse_id, vk::Format::eB10G11R11UfloatPack32, Aspect::eColor, true},
                    {17, options.normal, vk::Format::eR8G8B8A8Unorm, Aspect::eColor, false},
                    {18, options.gloss, vk::Format::eR8G8B8A8Unorm, Aspect::eColor, false},
                    {19, options.specular_colour, vk::Format::eR8G8B8A8Unorm, Aspect::eColor, false},
                    {23, options.specular, vk::Format::eB10G11R11UfloatPack32, Aspect::eColor, true},
                });
                if (!water_albedo || water_albedo_width != width ||
                    water_albedo_height != height) {
                    if (water_albedo) {
                        scheduler.Finish();
                    }
                    water_albedo =
                        VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
                    water_albedo.Create(vk::ImageCreateInfo{
                        .imageType = vk::ImageType::e2D,
                        .format = vk::Format::eR8G8B8A8Srgb,
                        .extent = {width, height, 1},
                        .mipLevels = 1,
                        .arrayLayers = 1,
                        .samples = vk::SampleCountFlagBits::e1,
                        .tiling = vk::ImageTiling::eOptimal,
                        .usage = vk::ImageUsageFlagBits::eTransferDst |
                                 vk::ImageUsageFlagBits::eSampled,
                        .initialLayout = vk::ImageLayout::eUndefined,
                    });
                    water_albedo_width = width;
                    water_albedo_height = height;
                    water_albedo_layout = vk::ImageLayout::eUndefined;
                }
                scheduler.EndRendering();
                // The albedo as bound above (General), read by the copy after the passes.
                const auto albedo_bound = scene_images.Bind(
                    albedo_id, vk::Format::eR8G8B8A8Srgb, Aspect::eColor, std::nullopt,
                    vk::AccessFlagBits2::eTransferRead, vk::PipelineStageFlagBits2::eTransfer);
                bound_images.push_back(albedo_bound);
                runtime.FlushBarriers();
                const auto copy_cmdbuf = scheduler.CommandBuffer();
                const vk::ImageMemoryBarrier2 to_dst{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = water_albedo_layout,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = vk::Image(water_albedo),
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                };
                copy_cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
                const vk::ImageCopy albedo_region{
                    .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                    .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                    .extent = {width, height, 1},
                };
                copy_cmdbuf.copyImage(albedo_bound.image, vk::ImageLayout::eGeneral,
                                      vk::Image(water_albedo),
                                      vk::ImageLayout::eTransferDstOptimal, albedo_region);
                const vk::ImageMemoryBarrier2 to_read{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(water_albedo),
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                };
                copy_cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
                water_albedo_layout = vk::ImageLayout::eGeneral;
                late.water_ready = true;
            }
            for (const auto& target : mirror_targets) {
                const RtProfileScope mirror_part{"RT water: mirror view"};
                const vk::DescriptorImageInfo mirror_info{.imageView = target.view,
                                                          .imageLayout = vk::ImageLayout::eGeneral};
                std::vector<vk::WriteDescriptorSet> mirror_writes(writes.begin(), writes.end());
                mirror_writes.push_back(
                    image_write(41, vk::DescriptorType::eStorageImage, mirror_info));
                auto mirror_pass = *mirror_pipeline;
#ifdef BB_SHARC
                if (shared_cache) {
                    mirror_pass = *sharc.mirror.pipeline;
                }
#endif
                dispatch(mirror_pass, *mirror_pipeline_layout, mirror_writes,
                         {.reflect_bounces = s32(std::clamp(options.reflect_bounces, 1u, 4u)),
                          .water_plane_y = target.plane_y,
                          .mirror_opaque = (target.undrawn ? 1 : 0) | (MirrorDebug() ? 2 : 0)},
                         target.image->info.size.width, target.image->info.size.height);
                ++mirror_frames;
            }
        }
        // Publish cumulative branch and sampled ray totals from the device buffer for logging.
        {
            const vk::MemoryBarrier2 to_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite |
                                 vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask =
                    vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_copy});
            cmdbuf.copyBuffer(reflect_counts->buffer, stats->buffer,
                              vk::BufferCopy{0, ReflectCountBase * sizeof(u32),
                                             ReflectCountWords * sizeof(u32)});
            cmdbuf.copyBuffer(reflect_counts->buffer, material->buffer,
                              vk::BufferCopy{ReflectCountStorageWords * sizeof(u32),
                                             ReflectSampleBase * sizeof(u32),
                                             ReflectSampleWords * sizeof(u32)});
            const vk::MemoryBarrier2 copied{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferRead |
                                 vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask =
                    vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite |
                                 vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
            ReportReflectCounts(frame.frame);
        }
        reflect_history_index ^= 1;
        reflect_history_valid = true;
    } else {
        reflect_history_valid = false;
    }

    // Path tracing's history and the camera it was made with. While raw light goes to Ray
    // Reconstruction no history is written, so the built-in denoiser starts fresh afterwards.
    if (!options.path_raw) {
        path_history_index ^= 1;
    }
    path_history_valid = !options.path_raw;
    camera_valid = true;
    prev_view = frame.view;
    prev_proj = view.proj;
    prev_jitter = view.jitter;
    prev_width = width;
    prev_height = height;
    recorded = true;
    recorded_frame = frame.frame;
    recorded_view = frame.view;
    recorded_proj = view.proj;
    recorded_jitter = view.jitter;
    recorded_width = width;
    recorded_height = height;
    // The volumetric fog runs later in the frame (ApplyFog, at the scene copy): the sprites
    // drawn before it go by last frame's run.
    fog_options = options.fog;
    fog_ran_last_frame = fog_applied_frame;
    fog_applied_frame = false;

    for (const auto& image : bound_images) {
        scene_images.Release(image);
    }
    return true;
}

/// The water pixel under the probe (rt_bounce.comp WATER_SURFACE, material[186-190]).
struct RtBounce::WaterProbe {
    float normal_x, normal_z; ///< the traced ripple normal (y up)
    float glints;             ///< luminance of the lamps' glints
    float reflection_height;  ///< the mirrored view ray's y (below 0: into the water)
    u32 frame;                ///< the shader's frame number
};

RtBounce::WaterProbe RtBounce::ProbedWater() const {
    WaterProbe probe;
    static_assert(sizeof(probe) == 5 * sizeof(u32));
    std::memcpy(&probe, static_cast<const u32*>(material->mapped) + 186, sizeof(probe));
    return probe;
}

// BB_RT_PATH_NOISE=1: reports where the raw light's noise comes from, before a denoiser sees it
// (docs/RT_SHADOWS.md, "Where the grain comes from"). TRACE PATH counts (StatsNoise) on one
// pixel in 64. While the camera stands still it sums the direct and indirect luminance and
// their change from last frame (two frames of one pixel differ by twice the noise's variance).
// It always counts the lamps in a pixel's list and its shadow rays. The counts lag the frames
// by the GPU's queue, so the report is a 600-frame sum, not one frame's numbers.
void RtBounce::ReportPathNoise() {
    for (u32 k = 0; k < NoiseWords; ++k) {
        const u32 word = static_cast<const u32*>(stats->mapped)[StatsNoise + k];
        noise_sums[k] += u32(word - noise_last[k]);
        noise_last[k] = word;
    }
    if (++noise_frames % 600 != 0) {
        return;
    }
    const auto s = std::exchange(noise_sums, {});
    const double n = double(std::max<u64>(s[0], 1)), rays = double(std::max<u64>(s[6], 1));
    const double direct = double(s[1]) / 4096.0 / n, indirect = double(s[3]) / 4096.0 / n;
    const auto noise = [&](u64 squares) {
        return std::sqrt(double(squares) / 4194304.0 / n / 2.0);
    };
    const double nd = noise(s[2]), ni = noise(s[4]), nb = noise(s[5]);
    const double power = std::max(nd * nd + ni * ni, 1e-12);
    std::printf("RT path: noise: camera still on %.0f%% of the samples; direct light %.4f, its "
                "noise %.4f (%.0f%% of it); indirect %.4f, its noise %.4f (%.0f%% of it); "
                "together %.4f, noise %.4f; of the noise's power direct %.0f%%, indirect "
                "%.0f%%; a pixel's list holds %.1f lamps, shadow rays to lamps %.2f, to the "
                "moon %.2f\n",
                100.0 * double(s[0]) / rays, direct, nd, direct > 0.0 ? 100.0 * nd / direct : 0.0,
                indirect, ni, indirect > 0.0 ? 100.0 * ni / indirect : 0.0, direct + indirect,
                nb, 100.0 * nd * nd / power, 100.0 * ni * ni / power, double(s[7]) / rays,
                double(s[8]) / rays, double(s[9]) / rays);
}

// The close-hit list (rt_bounce.comp PATH_CLOSE): how many paths a frame the list took, and how
// many found it full and went on in place. A 600-frame sum, like the noise report.
void RtBounce::ReportCloseHits(u32 pixels) {
    for (u32 k = 0; k < CloseWords; ++k) {
        const u32 word = static_cast<const u32*>(stats->mapped)[StatsCloseListed + k];
        close_sums[k] += u32(word - close_last[k]);
        close_last[k] = word;
    }
    if (++close_frames % 600 != 0) {
        return;
    }
    const auto s = std::exchange(close_sums, {});
    std::printf("RT path: close hits: %.0f paths a frame listed (%.1f%% of the pixels; the "
                "list holds %u), %.0f a frame in place (the list was full)\n",
                double(s[0]) / 600.0, 100.0 * double(s[0]) / 600.0 / double(std::max(pixels, 1u)),
                path_close_capacity, double(s[1]) / 600.0);
    if (path_close_check) {
        std::printf("RT path: close hits: of %llu listed paths %llu differ from the same path "
                    "in place\n",
                    static_cast<unsigned long long>(s[0]), static_cast<unsigned long long>(s[2]));
    }
}

// BB_RT_WATER_TRACE=<file>: writes one CSV line a frame for the water pixel under the probe (the
// menu's cursor): the traced ripple normal, where its reflection points, and what the
// reflection ray and the lamps returned. The words are read while the GPU may be writing the
// next frame's, so a line can mix two frames.
void RtBounce::TraceWaterProbe() const {
    static std::FILE* const trace = [] {
        const char* const path = std::getenv("BB_RT_WATER_TRACE");
        std::FILE* const file = path ? std::fopen(path, "w") : nullptr;
        if (file) {
            std::fputs("record,frame,normal_x,normal_z,reflection_height,reflectance,reflected,"
                       "glints,shaded_by,hit_entry,hit_distance\n",
                       file);
        }
        return file;
    }();
    static u32 last_frame = ~0u;
    if (!trace) {
        return;
    }
    const u32* const words = static_cast<const u32*>(material->mapped);
    const WaterProbe probe = ProbedWater();
    const u32 reflection = words[160];
    if (probe.frame == last_frame || !(reflection & 1u)) {
        return; // no new water pixel under the probe
    }
    last_frame = probe.frame;
    float hit_distance;
    std::memcpy(&hit_distance, words + 162, sizeof(hit_distance));
    std::fprintf(trace, "%llu,%u,%.4f,%.4f,%.3f,%.3f,%.4f,%.4f,%u,%d,%.3f\n",
                 (unsigned long long)records, probe.frame, probe.normal_x, probe.normal_z,
                 probe.reflection_height, ((reflection >> 8u) & 0xffu) / 255.0,
                 (reflection >> 16u) / 4096.0, probe.glints, (reflection >> 4u) & 15u,
                 words[161] == ~0u ? -1 : int(words[161]), hit_distance);
    std::fflush(trace);
}

// The reflection probe since the last report (rt_bounce.comp REFLECT, REFLECT_FINAL).
void RtBounce::ReportReflectProbe(u32 x, u32 y) {
#ifndef BB_PT_PUBLIC
    const bool origins_transition = reflect_origins_transition_tick != 0;
    if (origins_transition && scheduler.IsFree(reflect_origins_transition_tick)) {
        // Take a fresh baseline after all samples from before the switch have been written.
        reflect_origins_transition_tick = 0;
    }
#endif
    std::array<u32, 128> now{};
    std::memcpy(now.data(), material->mapped, sizeof(now));
    const u32 rays = now[85] - reflect_probe_last[0];
    const u32 finals = now[127] - reflect_probe_last[1];
#ifndef BB_PT_PUBLIC
    const u32 exact_origins = now[3] - reflect_origins_probe_last;
    reflect_origins_probe_last = now[3];
    if (finals != 0 || exact_origins != 0) {
        std::printf("RT reflect: probe (%u, %u): precise origins %s, %u frames with exact "
                    "matches, %u final frames\n",
                    x, y, origins_transition ? "transition" : reflect_origins ? "on" : "off",
                    exact_origins, finals);
    }
#endif
    // 0-3: rays ending at the sky / picture / cache / direct light. 4: their light. 5: the
    // hits' distance. 6-9: the bright rays (over 1.0), their light, how many of them hit the
    // picture, and how many are mostly lamp glow.
    std::array<u32, 10> kinds{};
    for (u32 k = 0; k < 10; ++k) {
        kinds[k] = now[86 + k] - reflect_probe_last[2 + k];
    }
    reflect_probe_last[0] = now[85];
    reflect_probe_last[1] = now[127];
    // The glass probe (material[128-141]).
    std::array<u32, 14> glass{};
    std::memcpy(glass.data(), static_cast<const u32*>(material->mapped) + 128, sizeof(glass));
    if (glass[11] != glass_probe_last) {
        glass_probe_last = glass[11];
        float f[8];
        for (u32 k = 0; k < 8; ++k) {
            std::memcpy(&f[k], &glass[k], sizeof(float));
        }
        const u32 entry = glass[0], behind_entry = glass[4];
        if (entry >= GlassEntries) {
            std::printf("RT glass: probe (%u, %u): no mesh of the scene there\n", x, y);
        } else {
            float past;
            std::memcpy(&past, &glass[12], sizeof(past));
            std::printf("RT glass: probe (%u, %u): entry %u at %.2f m, face y %.2f, gloss %.2f, "
                        "specular colour %.3f; behind it: %s%.1f cm, entry %u%s; past that: "
                        "%s%.1f cm, entry %u; marked: %s\n",
                        x, y, entry, f[1], f[2], f[5], f[6], f[3] < 0.0f ? "nothing within 3 m, " : "",
                        f[3] < 0.0f ? 0.0f : f[3] * 100.0f, behind_entry,
                        behind_entry == entry ? " (the same mesh)" : "",
                        past < 0.0f ? "nothing within 3 m, " : "", past < 0.0f ? 0.0f : past * 100.0f,
                        glass[13],
                        glass[7] == 1 ? "glass pane" : glass[7] == 2 ? "mirror" : "no glass mark");
            // Which face of each mesh the camera ray met (material[154]).
            const u32 fronts = static_cast<const u32*>(material->mapped)[154];
            if (fronts & 8u) {
                const auto side = [&](u32 bit) { return (fronts & bit) ? "front" : "back"; };
                std::printf("  faces met: entry %u %s, behind it %s, past that %s\n", entry,
                            side(1u), side(2u), side(4u));
            }
            // The meshes the probe's ray met, once each.
            if (describe_entry) {
                std::vector<u32> seen;
                for (const u32 e : {entry, behind_entry, glass[13]}) {
                    if (e < GlassEntries && std::find(seen.begin(), seen.end(), e) == seen.end()) {
                        seen.push_back(e);
                        std::printf("  %s\n", describe_entry(e).c_str());
                    }
                }
            }
        }
    }
    for (u32 k = 0; k < 10; ++k) {
        reflect_probe_last[2 + k] = now[86 + k];
    }
    // The sharp ray's trace at the probed glass or mirror pixel (material[142-153]): what the
    // reflection ray did, bounce by bounce, through nested mirrors and refraction.
    {
        std::array<u32, 12> trace{};
        std::memcpy(trace.data(), static_cast<const u32*>(material->mapped) + 142, sizeof(trace));
        if (trace[6] != reflect_trace_last) {
            reflect_trace_last = trace[6];
            static const char* kinds_text[6] = {"the sky map",      "the picture's sky",
                                                "the picture",      "the radiance cache",
                                                "albedo x direct",  "nothing (sky off)"};
            float first_t;
            std::memcpy(&first_t, &trace[5], sizeof(first_t));
            std::printf("RT reflect: trace (%u, %u): %u segment(s), %u mirror / %u pane "
                        "continuations; first hit entry %d at %.2f m, final entry %d, shaded by "
                        "%s; the first hit marked glass: %s; see-through %u, sharp %u, "
                        "bounces %u\n",
                        x, y, trace[0] + 1, trace[4] & 0xffu, (trace[4] >> 8u) & 0xffu,
                        trace[2] == 0xffffffffu ? -1 : int(trace[2]), first_t,
                        trace[3] == 0xffffffffu ? -1 : int(trace[3]),
                        kinds_text[std::min(trace[1], 5u)], trace[7] != 0 ? "true" : "false",
                        trace[11] & 1u, (trace[11] >> 1u) & 1u, trace[11] >> 8u);
            // A lit hit on a water bottom (material[158-159]): which branch lit it and how much.
            const u32 pw = static_cast<const u32*>(material->mapped)[158];
            if (pw & 16u) {
                static const char* fed[4] = {"?", "direct light alone",
                                             "its own cache patches + direct",
                                             "the surface's light above + direct"};
                static const char* albedo_from[5] = {"?", "the G-buffer", "its texture",
                                                     "the learned constant",
                                                     "the screen's bottom"};
                static const char* screen_fail[5] = {"", " (screen: behind the camera)",
                                                     " (screen: off screen)",
                                                     " (screen: the sky there)",
                                                     " (screen: depths apart)"};
                const u32 pv = static_cast<const u32*>(material->mapped)[159];
                const u32 fail = std::min((pw >> 12u) & 15u, 4u);
                char apart[32] = "";
                if (fail == 4) {
                    std::snprintf(apart, sizeof(apart), " by %.2f m", (pw >> 16u) / 4096.0);
                }
                std::printf("RT water: probe bottom: lit by %s; arriving %.4f, albedo %.3f "
                            "from %s%s%s\n",
                            fed[std::min(pw & 15u, 3u)], (pv & 0xffffu) / 4096.0,
                            (pv >> 16u) / 4096.0, albedo_from[std::min((pw >> 8u) & 15u, 4u)],
                            screen_fail[fail], apart);
                float bed[6]; // material[199-204]: the bed's albedo, the light arriving on it
                std::memcpy(bed, static_cast<const u32*>(material->mapped) + 199, sizeof(bed));
                std::printf("RT water: probe bottom colour: albedo (%.4f %.4f %.4f), light "
                            "arriving (%.4f %.4f %.4f)\n",
                            bed[0], bed[1], bed[2], bed[3], bed[4], bed[5]);
            }
            // The water pixel's reflected ray (material[160-162]): where the reflection's
            // light came from.
            const u32 wr = static_cast<const u32*>(material->mapped)[160];
            if (wr & 1u) {
                const u32 we = static_cast<const u32*>(material->mapped)[161];
                float wt;
                std::memcpy(&wt, static_cast<const u32*>(material->mapped) + 162, sizeof(wt));
                std::printf("RT water: probe reflection: shaded by %s; first hit entry %d at "
                            "%.2f m, light %.4f x F %.3f\n",
                            kinds_text[std::min((wr >> 4u) & 15u, 5u)],
                            we == 0xffffffffu ? -1 : static_cast<int>(we), wt,
                            (wr >> 16u) / 4096.0, ((wr >> 8u) & 0xffu) / 255.0);
                const WaterProbe probe = ProbedWater();
                std::printf("RT water: probe ripples: normal x %.3f z %.3f; the reflection "
                            "leaves at height %.2f%s; lamp glints %.4f\n",
                            probe.normal_x, probe.normal_z, probe.reflection_height,
                            probe.reflection_height < 0.0f ? " (into the water, mirrored)" : "",
                            probe.glints);
                // How much of the water the game shows there, and the bed under it
                // (material[191-193]).
                float surface[3];
                std::memcpy(surface, static_cast<const u32*>(material->mapped) + 191,
                            sizeof(surface));
                std::printf("RT water: probe surface: shown %.2f; at height %.3f, the bottom "
                            "%.3f m along the refracted ray\n",
                            surface[0], surface[1], surface[2]);
                // The water's own colour there (material[194-198]) and the light on it.
                float own[5];
                std::memcpy(own, static_cast<const u32*>(material->mapped) + 194, sizeof(own));
                if (own[3] < 0.0f) {
                    std::printf("RT water: probe own colour: (%.4f %.4f %.4f) of the light on "
                                "it, too faint to light\n",
                                own[0], own[1], own[2]);
                } else {
                    std::printf("RT water: probe own colour: (%.4f %.4f %.4f) of the light on "
                                "it: direct %.4f, bounced %.4f\n",
                                own[0], own[1], own[2], own[3], own[4]);
                }
                // The game's layer under the water there (material[205-210]).
                float layer[6];
                std::memcpy(layer, static_cast<const u32*>(material->mapped) + 205,
                            sizeof(layer));
                if (layer[0] > 0.0f) {
                    std::printf("RT water: probe layer: opacity %.3f, colour (%.4f %.4f %.4f); "
                                "the light on it: direct %.4f, bounced %.4f\n",
                                layer[0], layer[1], layer[2], layer[3], layer[4], layer[5]);
                }
            }
            // The game's fog applied over the water pixel (material[163]; WATER_SURFACE).
            const u32 wf = static_cast<const u32*>(material->mapped)[163];
            if (wf & 1u) {
                std::printf("RT water: probe fog: distance %.2f, height %.2f (class %u)\n",
                            ((wf >> 8u) & 0xffu) / 255.0, ((wf >> 16u) & 0xffu) / 255.0,
                            wf >> 24u);
            }
        }
    }
    if (finals == 0) {
        return;
    }
    float v[23]; // The final slot holds water depth when probing water.
    std::memcpy(v, &now[104], sizeof(v));
    if (v[20] <= 0.0f) {
        std::printf("RT reflect: probe (%u, %u): not reflecting (%s, gloss %.2f)\n", x, y,
                    v[20] < 0.0f ? "sky" : "gloss below the lowest", v[0]);
        return;
    }
    const auto share = [&](u32 n) { return rays ? 100.0 * n / rays : 0.0; };
    const u32 hits = kinds[1] + kinds[2] + kinds[3];
    if (v[21] > 1.5f) {
        // Path-traced water (WaterShade): Fresnel toward the camera, the reflected ray's light,
        // everything the water adds, and the distance to the bottom along the refracted ray.
        std::printf("RT reflect: probe (%u, %u) %.1f m (water): gloss %.2f, normal (%.2f %.2f "
                    "%.2f), n.v %.2f, F %.3f; reflected light (%.4f %.4f %.4f); added (%.4f "
                    "%.4f %.4f); the highlights before (%.4f %.4f %.4f); bottom %s%.2f m\n",
                    x, y, v[20], v[0], v[4], v[5], v[6], v[7], v[8], v[11], v[12], v[13], v[14],
                    v[15], v[16], v[17], v[18], v[19], v[22] < 0.0f ? "none, " : "",
                    v[22] < 0.0f ? 0.0f : v[22]);
        return;
    }
    float game_gloss, sharp;
    std::memcpy(&game_gloss, static_cast<const u32*>(material->mapped) + 184, sizeof(float));
    std::memcpy(&sharp, static_cast<const u32*>(material->mapped) + 185, sizeof(float));
    std::printf("RT reflect: probe sharp: the game's gloss %.2f, Sharp highlights amount %.2f "
                "-> gloss %.2f\n",
                game_gloss, sharp, v[0]);
    std::printf("RT reflect: probe (%u, %u) %.1f m%s: gloss %.2f, F0 (%.3f %.3f %.3f), normal "
                "(%.2f %.2f %.2f), n.v %.2f, F (%.3f %.3f %.3f); light (%.4f %.4f %.4f) x F = "
                "added (%.4f %.4f %.4f); the game's specular before (%.4f %.4f %.4f); rays %u: "
                "sky %.0f%%, picture %.0f%%, cache %.0f%%, direct %.0f%%, light %.4f, hits at "
                "%.1f m\n",
                x, y, v[20], v[21] > 0.5f ? " (glass)" : "", v[0], v[1], v[2], v[3], v[4],
                v[5], v[6], v[7], v[8], v[9], v[10],
                v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], v[19], rays,
                share(kinds[0]), share(kinds[1]), share(kinds[2]), share(kinds[3]),
                rays ? kinds[4] / 256.0 / rays : 0.0, hits ? kinds[5] / 64.0 / hits : 0.0);
    // Lamps seen (material[211-220]): the sprite lights the pixel's own reflection ray met.
    {
        std::array<float, 9> seen{};
        std::memcpy(seen.data(), static_cast<const u32*>(material->mapped) + 211, sizeof(seen));
        const u32 lamp = static_cast<const u32*>(material->mapped)[220];
        if (seen[0] > 0.0f) {
            std::printf("RT reflect: probe lamps seen: the pixel's own ray counts %.2f, "
                        "roughness %.4f; it saw (%.4f %.4f %.4f) of the sprite lights",
                        seen[0], seen[1], seen[2], seen[3], seen[4]);
            if (lamp != 0xffffffffu) {
                std::printf("; the brightest: lamp %u, %.2f m along the ray, half width %.2f "
                            "m, half height %.2f m, shown by %s; its highlight's share to the "
                            "ray %.2f\n",
                            lamp & 0xffffffu, seen[6], seen[7], seen[8],
                            (lamp >> 24) == 1 ? "the picture's effects" : "its learned glow",
                            seen[5]);
            } else {
                std::printf("; it met none\n");
            }
        }
    }
    // Flicker counters (docs/RT_SHADOWS.md, "Reflection flicker"): REFLECT's bright rays
    // (material[92-95]; 176 counts the off-screen ones) and the cell's light through the filter
    // (TEMPORAL 164-169, 175, 177; REFLECT_FINAL 170-173, 178-179; 174 is a value, not a
    // counter). They show whether the cell keeps its history, how much it changes a frame
    // before and after the blur, and whether the pixel finds cells on its own surface.
    std::array<u32, 20> f{};
    for (u32 k = 0; k < 20; ++k) {
        const u32 word = static_cast<const u32*>(material->mapped)[164 + k];
        f[k] = word - reflect_filter_last[k];
        reflect_filter_last[k] = word;
    }
    std::printf("RT reflect: probe bright rays: %u of %u over 1.0 (%.1f%%), their light %.0f%% of "
                "the rays' (%.2f each); of them %u on the picture, %u mostly the lamps' glow, %u "
                "off-screen\n",
                kinds[6], rays, share(kinds[6]), kinds[4] ? 100.0 * kinds[7] / kinds[4] : 0.0,
                kinds[6] ? kinds[7] / 256.0 / kinds[6] : 0.0, kinds[8], kinds[9], f[12]);
    const auto spread = [](double n, double sum, double squares) {
        const double mean = n > 0.0 ? sum / n : 0.0;
        return std::sqrt(std::max(n > 0.0 ? squares / n - mean * mean : 0.0, 0.0));
    };
    const double tn = f[0], bn = f[6];
    std::printf("RT reflect: probe filter: %u frames, %u without history, %u with the normal "
                "turned over 37 deg, history %.1f frames; after the temporal %.4f (spread %.4f), "
                "changing %.4f a frame; at the pixel %.4f (spread %.4f), changing %.4f a frame, "
                "%.1f of 4 cells on its surface, %u frames none; history fetched %.2f cells "
                "off\n",
                f[0], f[1], f[13], tn > 0.0 ? f[2] / 16.0 / tn : 0.0,
                tn > 0.0 ? f[3] / 4096.0 / tn : 0.0, spread(tn, f[3] / 4096.0, f[4] / 65536.0),
                tn > 0.0 ? f[5] / 4096.0 / tn : 0.0, bn > 0.0 ? f[7] / 4096.0 / bn : 0.0,
                spread(bn, f[7] / 4096.0, f[8] / 65536.0), bn > 0.0 ? f[9] / 4096.0 / bn : 0.0,
                bn > 0.0 ? f[15] / bn : 0.0, f[14], tn > 0.0 ? f[11] / 4096.0 / tn : 0.0);
    // The steadier filter (TEMPORAL, material[180-183]; docs/RT_SHADOWS.md, "Steadier
    // reflections"): frames the new sample was held, the light it lost against what the cell
    // kept, frames with history from a neighbour, and frames kept only by the wider normal gate.
    const double lost = f[17] / 4096.0, after = f[3] / 4096.0;
    std::printf("RT reflect: probe hold: %u of %u frames the new sample held (%.0f%% of the "
                "light), %u the history from a neighbour, %u kept only by the wider normal "
                "gate\n",
                f[16], f[0], lost + after > 0.0 ? 100.0 * lost / (lost + after) : 0.0, f[18],
                f[19]);
}

// BB_RT_TIMING: times the parts of the trace pass (rt_bounce.comp PATH_TIMING, stats 96-113).
// The counters wrap within a few frames, so they are read every frame from host memory (the
// last finished frame's values) and their deltas are summed. Reports every 600 frames.
void RtBounce::ReportPathTiming() {
    const auto* words = static_cast<const u32*>(stats->mapped) + 96;
    for (u32 i = 0; i < TimingWords; ++i) {
        timing_sums[i] += u32(words[i] - timing_last[i]);
        timing_last[i] = words[i];
    }
    // The indirect path's parts (stats 128-131).
    const auto* parts_words = static_cast<const u32*>(stats->mapped) + 128;
    for (u32 i = 0; i < 4; ++i) {
        timing_part_sums[i] += u32(parts_words[i] - timing_part_last[i]);
        timing_part_last[i] = parts_words[i];
    }
    if (++timing_records < 600) {
        return;
    }
    const double pixels = double(std::max<u64>(timing_sums[6], 1));
    double total = 0.0;
    for (u32 i = 0; i < 6; ++i) {
        total += double(timing_sums[i]);
    }
    double parts_total = 0.0;
    for (u32 i = 0; i < 4; ++i) {
        total += double(timing_part_sums[i]);
        parts_total += double(timing_part_sums[i]);
    }
    const double indirect = double(timing_sums[4]) + parts_total;
    static constexpr const char* parts[6] = {"setup (G-buffer, leaf test)", "lamps",
                                             "the moon",                  "leaf back sides",
                                             "indirect path",             "the rest"};
    std::printf("RT path timing: %llu timed pixels over %llu frames (1 in 16), %.0f clock "
                "cycles a pixel:\n",
                (unsigned long long)timing_sums[6], (unsigned long long)timing_records,
                total * 64.0 / pixels);
    for (u32 i = 0; i < 6; ++i) {
        const double cycles = i == 4 ? indirect : double(timing_sums[i]);
        std::printf("  %5.1f%%  %7.0f cycles/pixel  %s\n",
                    total > 0.0 ? 100.0 * cycles / total : 0.0, cycles * 64.0 / pixels,
                    parts[i]);
    }
    static constexpr const char* path_parts[4] = {"first hits (traversal)", "hit albedo (textures)",
                                                  "cache lookups", "direct light at hits"};
    for (u32 i = 0; i < 4; ++i) {
        std::printf("    %5.1f%%  %7.0f cycles/pixel    of it: %s\n",
                    total > 0.0 ? 100.0 * double(timing_part_sums[i]) / total : 0.0,
                    double(timing_part_sums[i]) * 64.0 / pixels, path_parts[i]);
    }
    std::printf("    %5.1f%%  %7.0f cycles/pixel    of it: the path's own work, picture test\n",
                total > 0.0 ? 100.0 * double(timing_sums[4]) / total : 0.0,
                double(timing_sums[4]) * 64.0 / pixels);
    const auto per = [&](u32 i) { return double(timing_sums[i]) / pixels; };
    std::printf("RT path timing: per pixel %.2f lamp shadow rays, %.2f moon rays, %.1f%% leaf "
                "pixels; paths: %.1f%% hit something, ending in the sky %.1f%%, the picture "
                "%.1f%%, the cache %.1f%%, direct light at the hit %.1f%%, through a leaf "
                "%.1f%%\n",
                per(7), per(8), 100.0 * per(9), 100.0 * per(15), 100.0 * per(10),
                100.0 * per(11), 100.0 * per(12), 100.0 * per(13), 100.0 * per(14));
    // Alpha-tested candidates (leaves, grass, hair) each ray stopped at for the shader's test.
    const double shadow_rays = double(timing_sums[7] + timing_sums[8]);
    std::printf("RT path timing: alpha-tested candidates tested: %.1f a pixel by the indirect "
                "rays, %.1f a shadow ray (%.1f a pixel)\n",
                per(16), shadow_rays > 0.0 ? double(timing_sums[17]) / shadow_rays : 0.0,
                per(17));
    timing_sums = {};
    timing_part_sums = {};
    timing_records = 0;
}

// BB_RT_PATH_SPAN: the trace pass's timeline (rt_bounce.comp PATH_SPAN). The host copy holds
// the last finished frame's words. The per-frame ones (first start, latest end, latest start)
// are summed per read, the others by their deltas. Reports every 300 frames.
void RtBounce::ReportPathSpan() {
    const auto* words = static_cast<const u32*>(path_span_read->mapped);
    // Word indices; must match SpanFirst, SpanLastEnd, SpanLastStart, SpanFrames ... in
    // rt_bounce.comp.
    static constexpr u32 Frames = 3, Subgroups = 4, Lanes = 5, DirectUs = 6, RestUs = 7,
                         Ends = 8, Lives = 72, Starts = 136, Bins = 64;
    static constexpr double EndBinMs = 0.25, LifeBinMs = 0.1;
    if (words[Frames] != span_last[Frames] && words[1] != 0) {
        span_end_sum += words[1] * 1e-6;
        span_start_sum += words[2] * 1e-6;
        ++span_reads;
    }
    for (u32 i = Frames; i < Starts + Bins; ++i) {
        span_sums[i] += u32(words[i] - span_last[i]);
        span_last[i] = words[i];
    }
    if (++span_records < 300 || span_reads == 0) {
        return;
    }
    const double subgroups = double(std::max<u64>(span_sums[Subgroups], 1));
    // The time by which a share of the subgroups had ended (or started), from the histogram.
    const auto by = [&](u32 base, double share, double bin_ms) {
        const double want = share * subgroups;
        double seen = 0.0;
        for (u32 b = 0; b < Bins; ++b) {
            seen += double(span_sums[base + b]);
            if (seen >= want) {
                return (b + 1) * bin_ms;
            }
        }
        return Bins * bin_ms;
    };
    const double direct = double(span_sums[DirectUs]), rest = double(span_sums[RestUs]);
    std::printf("RT path span: %llu frames, the pass %.2f ms (last subgroup ends), the last "
                "subgroup starts at %.2f ms; %.0f subgroups a frame, %.1f lanes each\n",
                (unsigned long long)span_reads, span_end_sum / double(span_reads),
                span_start_sum / double(span_reads),
                subgroups / double(std::max<u64>(span_sums[Frames], 1)),
                double(span_sums[Lanes]) / subgroups);
    std::printf("RT path span: subgroups ended by 25%% %.2f ms, 50%% %.2f, 75%% %.2f, 90%% %.2f, "
                "99%% %.2f, 99.9%% %.2f; started by 50%% %.2f, 99%% %.2f\n",
                by(Ends, 0.25, EndBinMs), by(Ends, 0.5, EndBinMs), by(Ends, 0.75, EndBinMs),
                by(Ends, 0.9, EndBinMs), by(Ends, 0.99, EndBinMs), by(Ends, 0.999, EndBinMs),
                by(Starts, 0.5, EndBinMs), by(Starts, 0.99, EndBinMs));
    std::printf("RT path span: a subgroup lives: median %.1f ms, 90%% %.1f, 99%% %.1f, 99.9%% "
                "%.1f, mean %.2f; of its life %.0f%% before the bounce (setup, direct light), "
                "%.0f%% the bounce and writing\n",
                by(Lives, 0.5, LifeBinMs), by(Lives, 0.9, LifeBinMs), by(Lives, 0.99, LifeBinMs),
                by(Lives, 0.999, LifeBinMs), (direct + rest) * 1e-3 / subgroups,
                100.0 * direct / std::max(direct + rest, 1.0),
                100.0 * rest / std::max(direct + rest, 1.0));
    std::string ends;
    for (u32 b = 0; b < Bins; ++b) {
        if (span_sums[Ends + b] != 0) {
            ends += fmt::format(" {:.2f}:{:.1f}%", (b + 1) * EndBinMs,
                                100.0 * double(span_sums[Ends + b]) / subgroups);
        }
    }
    std::printf("RT path span: ended per 0.25 ms:%s\n", ends.c_str());
    span_sums = {};
    span_end_sum = span_start_sum = 0.0;
    span_reads = 0;
    span_records = 0;
}

// Pixels of the reflections' final pass by branch (rt_bounce.comp CountPixels, every 16th
// frame; stats 114-127, copied from the device's counters each frame). Deltas are summed and
// reported every 600 frames, per sampled frame and as shares of the surface pixels.
void RtBounce::ReportReflectCounts(u32 frame_number) {
    const auto* words = static_cast<const u32*>(stats->mapped) + ReflectCountBase;
    for (u32 i = 0; i < ReflectCountWords; ++i) {
        reflect_count_sums[i] += u32(words[i] - reflect_count_last[i]);
        reflect_count_last[i] = words[i];
    }
    if ((frame_number & 15u) == 0) {
        ++reflect_count_frames;
    }
    if (++reflect_count_records < 600) {
        return;
    }
    if (BbPtLog::Detailed()) {
        const double frames = double(std::max<u64>(reflect_count_frames, 1));
        const double surface = double(std::max<u64>(reflect_count_sums[0], 1));
        const auto line = [&](u32 i) { return double(reflect_count_sums[i]) / frames / 1000.0; };
        const auto share = [&](u32 i) { return 100.0 * double(reflect_count_sums[i]) / surface; };
        std::printf("RT reflect counts: a frame %.0f k surface pixels; pane rays %.0f k (%.1f%%), "
                    "panes %.0f k; surface-mesh rays %.0f k (%.1f%%): glass %.0f k, mirrors %.0f k, "
                    "water %.0f k; reflected %.0f k (%.1f%%); rays: wet ground %.0f k (%.1f%%), "
                    "sharp %.0f k, through panes %.0f k\n",
                    line(0), line(1), share(1), line(2), line(3), share(3), line(4), line(5),
                    line(6), line(9), share(9), line(7), share(7), line(8), line(10));
        // The reflecting pixels by gloss tier (rt_bounce.comp ReflectTier; the glossy tier is the
        // rest). Each tier's rays per cell derive from the "Reflection rays" slider
        // (BbSettings::ReflectRaysByTier).
        const double glossy =
            double(reflect_count_sums[9]) - double(reflect_count_sums[11] + reflect_count_sums[12]);
        std::printf("RT reflect counts: reflected by gloss: rough %.0f k (%.1f%%), mid %.0f k "
                    "(%.1f%%), glossy %.0f k (%.1f%%)\n",
                    line(11), share(11), line(12), share(12), glossy / frames / 1000.0,
                    100.0 * glossy / surface);
    }
    reflect_count_sums = {};
    reflect_count_records = 0;
    reflect_count_frames = 0;
}

// The reflections' specular inputs since the last report (rt_bounce.comp MATERIAL).
void RtBounce::ReportMaterial() {
    std::array<u32, 128> now{};
    std::memcpy(now.data(), material->mapped, sizeof(now));
    std::array<u32, 128> d{};
    for (size_t k = 0; k < d.size(); ++k) {
        d[k] = now[k] - material_last[k];
    }
    const bool first = !material_started;
    material_started = true;
    material_last = now;
    if (first || d[0] == 0) {
        return;
    }
    const auto fixed = [](u32 v, u32 n) { return n ? v / 1024.0 / n : 0.0; };
    std::printf("RT reflect: %u samples; G-buffer normal . depth normal: world %.3f, view %.3f\n",
                d[0], fixed(d[1], d[0]) - 1.0, fixed(d[2], d[0]) - 1.0);
    for (u32 b = 0; b < 10; ++b) {
        const u32* s = &d[4 + 6 * b];
        if (s[0] == 0) {
            continue;
        }
        std::printf("RT reflect: gloss %.1f-%.1f: %5.1f%%, F0 %.4f, F %.4f, n.v %.2f, specular "
                    "light %.4f, diffuse light %.4f\n",
                    b / 10.0, (b + 1) / 10.0, 100.0 * s[0] / d[0], fixed(s[1], s[0]),
                    fixed(s[2], s[0]), fixed(s[5], s[0]), fixed(s[3], s[0]), fixed(s[4], s[0]));
    }
    if (d[84] != 0) {
        float p[20];
        std::memcpy(p, &now[64], sizeof(p));
        std::printf("RT reflect: probe %.1f m: gloss %.3f, F0 (%.4f %.4f %.4f), G-buffer 3 a %.3f, "
                    "normal G-buffer (%.2f %.2f %.2f) depth (%.2f %.2f %.2f), n.v %.2f, specular "
                    "light (%.4f %.4f %.4f), diffuse light (%.4f %.4f %.4f)\n",
                    p[18], p[0], p[1], p[2], p[3], p[17], p[4], p[5], p[6], p[7], p[8], p[9],
                    p[16], p[10], p[11], p[12], p[13], p[14], p[15]);
    }
}

// The path probe (rt_bounce.comp PathProbe; docs/RT_SHADOWS.md, "The Doll's bonnet, close
// bounces"): the probed pixel's direct light, light by light, with what each shadow ray met.
void RtBounce::ReportPathProbe(u32 x, u32 y, const std::array<float, 3>& camera) {
    std::array<u32, PathProbeWords> w{};
    std::memcpy(w.data(), path_probe->mapped, sizeof(w));
    if (w[0] == 0 || w[0] == path_probe_frame) {
        return;
    }
    // The probe's one-based stamp must reach the last frame before the switch.
    const char* floor_interval = path_probe_frame < path_reject_self_floor_change
                                     ? "transition"
                                     : path_reject_self_floor ? "on" : "off";
#ifndef BB_PT_PUBLIC
    const char* precise_interval = path_probe_frame < path_precise_origins_change
                                       ? "transition"
                                       : path_precise_origins ? "on" : "off";
#endif
    path_probe_frame = w[0];
    const auto f = [&](u32 i) { return std::bit_cast<float>(w[i]); };
    std::printf("RT path: probe (%u, %u) at %.2f m: point (%.2f %.2f %.2f), geometric normal "
                "(%.2f %.2f %.2f), shading normal (%.2f %.2f %.2f), base ray offset %.2f mm; "
                "direct %.4f of %.4f unshadowed%s%s\n",
                x, y, f(11), f(1), f(2), f(3), f(4), f(5), f(6), f(7), f(8), f(9),
                1000.0 * f(10), f(60), f(61),
                w[62] == 1   ? ", a leaf"
                : w[62] == 2 ? ", a leaf lying on something (no light from behind)"
                             : "",
                describe_point ? describe_point({f(1), f(2), f(3)}).c_str() : "");
#ifndef BB_PT_PUBLIC
    // Match the material stamp to the probed frame so an old choice cannot leak onto a cell.
    if (w[58] == w[0]) {
        const auto unorm = [](u32 word) { return float(word & 0xffffu) / 65535.0f; };
        const float p = unorm(w[127] >> 16);
        std::printf("  expanded sampling: diffuse albedo (%.5f %.5f %.5f), "
                    "reflection %.2f%%, diffuse %.2f%% of active samples\n",
                    unorm(w[63]), unorm(w[63] >> 16), unorm(w[127]), 100.0f * p, 100.0f * (1.0f - p));
    }
#endif
    const std::string camera_class = w[113] == ~0u ? "none" : std::to_string(w[113]);
    std::printf("  camera light: %u classes, class %s, animated hit %s, direction (%.4g %.4g %.4g), "
                "source (%.4g %.4g %.4g), direct (%.4g %.4g %.4g), highlight (%.4g %.4g %.4g)\n",
                w[112], camera_class.c_str(), w[114] != 0 ? "yes" : "no", f(115), f(116), f(117),
                f(118), f(119), f(120), f(121), f(122), f(123), f(124), f(125), f(126));
    // The depths the geometric normal is built from (it can turn NaN at close range) and the
    // path's first bounce (what the close hits land on).
    std::printf("  normal from depth: centre %.9g, left %.9g, right %.9g, up %.9g, down %.9g; "
                "dx (%.4g %.4g %.4g), dy (%.4g %.4g %.4g), cross (%.4g %.4g %.4g)\n",
                f(84), f(85), f(86), f(87), f(88), f(92), f(93), f(94), f(95), f(96), f(97),
                f(89), f(90), f(91));
    if (w[98] == 0) {
        std::printf("  first bounce: met nothing\n");
    } else if (w[98] == 2) {
        std::printf("  first bounce: skipped\n");
    } else {
        const std::string what =
            w[99] == 0xffffffu   ? std::string("a character (animated)")
            : w[99] == 0xfffffeu ? std::string("a culled animated mesh, held at its last pose")
            : describe_entry     ? describe_entry(w[99])
                                 : fmt::format("entry {}", w[99]);
        std::printf("  first bounce: met %s at %.2f mm%s%s\n", what.c_str(), 1000.0 * f(100),
                    (w[101] & 1u) ? ", a close hit" : "", (w[101] & 2u) ? ", a leaf" : "");
    }
    // The pixel's leaf test (rt_bounce.comp PixelLeafFactor): what it hit at the pixel's depth
    // and which hit judged it a leaf. A static entry is judged by its marks; a live alpha part
    // by the shader family and the model's marks at capture.
    {
        const auto name = [&](u32 custom, u32 geometry) {
            if (custom == ~0u) {
                return std::string("nothing");
            }
            if (custom == 0xffffffu) {
                return std::string("a character (animated)");
            }
            if (custom == 0xfffffeu) {
                return std::string("a culled animated mesh, held at its last pose");
            }
            if (custom >= GlassEntries) {
                return fmt::format("live alpha part {} (a draw captured this frame)",
                                   custom + geometry - GlassEntries);
            }
            return describe_entry ? describe_entry(custom + geometry)
                                  : fmt::format("entry {}", custom + geometry);
        };
        const u32 kind = w[102] & 3u;
        if (kind == 0) {
            std::printf("  leaf test: no mesh within the tolerance at the pixel\n");
        } else {
            std::printf("  leaf test: %s confirmed; committed hit at %.3f m: %s; AlphaLeaf says "
                        "%s (marks 0x%x); %s; factor %.2f -> %s\n",
                        fmt::format("{} alpha candidate{}", w[107], w[107] == 1 ? "" : "s")
                            .c_str(),
                        f(106), name(w[103], w[104]).c_str(),
                        (w[110] & 1u) ? "leaf" : "not a leaf", w[110] >> 8,
                        (w[102] & 4u)
                            ? fmt::format("judged by the alpha hit {}", name(w[108], w[109]))
                                  .c_str()
                            : kind == 3 ? "an opaque hit: judged by its entry's marks or votes"
                                        : "the last alpha hit judged not a leaf",
                        f(111), f(111) > 0.0f ? "a leaf" : "not a leaf");
        }
    }
    const u32 count = std::min(w[59], PathProbeLights);
    for (u32 k = 0; k < count; ++k) {
        const u32 b = 12 + 8 * k;
        const u32 id = w[b] & 0xffu;
        const bool back = (w[b] & 0x100u) != 0; // the shadow ray of a leaf's back side
        std::string light = fmt::format("{}{}", id == 255 ? "moon" : fmt::format("lamp {}", id),
                                        back ? " (back side)" : "");
        std::string met;
        if (w[b + 4] == ~0u) {
            met = "nothing";
        } else {
            const u32 custom = w[b + 4];
            met = custom == 0xffffffu   ? std::string("a character (animated)")
                  : custom == 0xfffffeu ? std::string("a culled animated mesh, held at its last "
                                                      "pose")
                  : custom >= GlassEntries
                      ? fmt::format("a character's alpha-tested part {}", custom + w[b + 5] - GlassEntries)
                      : fmt::format("mesh {}", custom + w[b + 5]);
            met += fmt::format(" at {:.3f} m, its {} face", f(b + 6),
                               (w[b + 7] & 1u) ? "front" : "back");
        }
        if (w[b + 7] & 2u) {
            // rt_bounce.comp HiddenLayer: a layer the game culls, hovering over the surface.
            met = fmt::format("(stepped through mesh {}, a hidden layer) {}",
                              (w[b + 7] >> 16) - 1, met);
        }
        std::printf("  %s: light %.4f, let through %.2f; shadow ray to %.2f m met %s\n",
                    light.c_str(), f(b + 1), f(b + 2), f(b + 3), met.c_str());
        // Every character surface on a lamp's ray, nearest the lamp first (rt_bounce.comp
        // ProbeLampCharacters): shows what the lamp core's rules let through.
        if (id != 255) {
            const u32 c = 128 + 20 * k;
            if (w[c + 3] == 0) {
                std::printf("    lamp at (%.2f %.2f %.2f); no character on the ray\n", f(c),
                            f(c + 1), f(c + 2));
            } else {
                std::string hits;
                for (u32 h = 0; h < std::min(w[c + 3], 5u); ++h) {
                    const u32 i = c + 4 + 3 * h;
                    hits += fmt::format("{}{:.3f} m ({:.1f} cm from the lamp's centre, {}{})",
                                        h ? ", " : "", f(i), f(i + 1) * 100.0f,
                                        (w[i + 2] & 1u) ? "turned toward the lamp"
                                                        : "turned toward the surface",
                                        (w[i + 2] & 2u) ? ", alpha-tested part" : "");
                }
                std::printf("    lamp at (%.2f %.2f %.2f); %u character faces on the ray, "
                            "nearest the lamp: %s\n",
                            f(c), f(c + 1), f(c + 2), w[c + 3], hits.c_str());
            }
        }
        // The moon ray met nothing: list the cached boxes it crosses on the CPU. Crossing none
        // means the occluder has no entry. Crossing some means the entry exists but the ray
        // finds no triangle in it (a gap, or the entry is out of the TLAS; the flags say).
        if (id == 255 && w[b + 4] == ~0u && describe_ray) {
            std::printf("%s\n",
                        describe_ray({f(1), f(2), f(3)},
                                     {recorded_sun[0], recorded_sun[1], recorded_sun[2]})
                            .c_str());
        }
        // The moon ray met a static mesh: print its full identity.
        if (id == 255 && w[b + 4] != ~0u && w[b + 4] < GlassEntries && w[b + 4] != 0xffffffu &&
            w[b + 4] != 0xfffffeu && describe_entry) {
            std::printf("  moon blocker: %s\n", describe_entry(w[b + 4] + w[b + 5]).c_str());
        }
    }
    // The window lights' rays since the last report (rt_bounce.comp ProbeWindowLight).
    {
        const u32 frames_at = PathProbeWindows + 5 * MaxWindowLights;
        const u32 frames = w[frames_at] - path_probe_windows[2 * MaxWindowLights];
        path_probe_windows[2 * MaxWindowLights] = w[frames_at];
        for (u32 j = 0; j < MaxWindowLights; ++j) {
            const u32 b = PathProbeWindows + 5 * j;
            const u32 reached = w[b + 3] - path_probe_windows[2 * j];
            const u32 through = w[b + 4] - path_probe_windows[2 * j + 1];
            path_probe_windows[2 * j] = w[b + 3];
            path_probe_windows[2 * j + 1] = w[b + 4];
            if (reached == 0) {
                continue;
            }
            if (w[b] == ~0u) {
                std::printf("  window light %u (a placed beam): of %u frames its ray reached "
                            "the rectangle's plane on %u and came through on %u\n",
                            j, frames, reached, through);
            } else {
                std::printf("  window light %u (mesh %u): of %u frames its ray reached the "
                            "window's box on %u and came through on %u\n",
                            j, w[b], frames, reached, through);
            }
            if (through == reached) {
                continue;
            }
            const u32 met = w[b + 1];
            if (met == ~0u) {
                std::printf("    the last blocked ray met nothing\n");
            } else if (met == w[b]) {
                std::printf("    the last blocked ray met the window itself at %.2f m (a pane "
                            "facing away, or another wall's)\n",
                            f(b + 2));
            } else if (met >= GlassEntries || !describe_entry) {
                std::printf("    the last blocked ray met %s at %.2f m\n",
                            met == 0xffffffu   ? "a character (animated)"
                            : met == 0xfffffeu ? "a culled animated mesh, held at its last pose"
                                               : "a character's alpha-tested part",
                            f(b + 2));
            } else {
                std::printf("    the last blocked ray met at %.2f m: %s\n", f(b + 2),
                            describe_entry(met).c_str());
            }
        }
    }
    // Report sky and first-hit counts for this interval so rare bright samples remain visible.
    std::array<u32, 20> sky{};
    for (u32 i = 0; i < sky.size(); ++i) {
        sky[i] = w[228 + i] - path_probe_sky[i];
        path_probe_sky[i] = w[228 + i];
    }
    std::array<u32, 3> first_contact{};
    for (u32 i = 0; i < first_contact.size(); ++i) {
        first_contact[i] = w[PathProbeFirstContact + i] - path_probe_first_contact[i];
        path_probe_first_contact[i] = w[PathProbeFirstContact + i];
    }
    if (sky[16] != 0) {
        std::printf("  traced paths: %u, %u with nearby floor, %u with first hit within 2 mm, "
                    "%u with both; ignore false floors %s, %u tiny floor candidates, "
                    "%u opposite-face camera triangle matches, %u matches ending at sky\n",
                    sky[16], sky[17], sky[18], sky[19], floor_interval, first_contact[0],
                    first_contact[1], first_contact[2]);
    }
#ifndef BB_PT_PUBLIC
    // The counters span reports, while the offset and correction belong to the last exact path.
    constexpr std::array<u32, 4> PreciseWords{52, 53, 54, 57};
    std::array<u32, PreciseWords.size()> precise{};
    for (u32 i = 0; i < PreciseWords.size(); ++i) {
        const u32 word = PreciseWords[i];
        precise[i] = w[word] - std::exchange(path_probe_precise[i], w[word]);
    }
    std::printf("  precise ray origins %s: %u eligible, %u exact, %u exact reaching sky, "
                "%u exact with first hit within 2 mm",
                precise_interval, precise[0], precise[1], precise[2], precise[3]);
    if (precise[1] != 0) {
        std::printf(", latest exact bias %.3f mm, depth correction %+.3f mm",
                    f(55) * 1000.0, f(56) * 1000.0);
    }
    std::printf("\n");
#endif
    if (sky[0] != 0 || sky[2] != 0 || sky[4] != 0 || sky[6] != 0) {
        std::printf("  sky misses by segment (count, total light): first %u, %.5f; second %u, "
                    "%.5f; third %u, %.5f; fourth %u, %.5f\n",
                    sky[0], sky[1] / 4096.0, sky[2], sky[3] / 4096.0,
                    sky[4], sky[5] / 4096.0, sky[6], sky[7] / 4096.0);
        std::printf("  sky misses (count, total light): skipped hidden layer %u, %.5f; "
                    "first hit within 2 mm %u, %.5f; nearby floor %u, %.5f; downward %u, %.5f\n",
                    sky[8], sky[9] / 4096.0, sky[10], sky[11] / 4096.0,
                    sky[12], sky[13] / 4096.0, sky[14], sky[15] / 4096.0);
        const auto entry_name = [&](u32 entry) {
            if (entry == 0xffffffu) {
                return std::string("a character (animated)");
            }
            if (entry == 0xfffffeu) {
                return std::string("a culled animated mesh, held at its last pose");
            }
            if (entry >= GlassEntries) {
                return std::string("a live alpha part");
            }
            return describe_entry ? describe_entry(entry) : fmt::format("entry {}", entry);
        };
        const std::string hit = w[251] == ~0u ? "no first hit" :
            fmt::format("first hit {} at {:.2f} mm, normal Y {:.3f}", entry_name(w[251]),
                        f(252) * 1000.0, f(255));
        const std::string skipped = w[253] == ~0u ? "no hidden layer skipped" :
            fmt::format("last hidden layer skipped: {}", entry_name(w[253]));
        std::printf("  latest sky miss: segment %u, adjusted first offset %.2f mm, floor "
                    "distance %.2f mm (zero if absent), final direction Y %.3f; %s; %s\n",
                    w[248], f(249) * 1000.0, f(250) * 1000.0, f(254), hit.c_str(), skipped.c_str());
    }
    // Where this pixel's indirect paths ended since the last report.
    std::array<u32, 20> d{};
    for (u32 i = 0; i < 20; ++i) {
        d[i] = w[64 + i] - path_probe_ends[i];
        path_probe_ends[i] = w[64 + i];
    }
    if (d[18] == 0) {
        return;
    }
    static constexpr const char* Ends[6] = {"sky", "picture", "cache", "close hit (own shadow rays)",
                                            "direct at the hit", "through a leaf"};
    std::string ends;
    for (u32 k = 0; k < 6; ++k) {
        const u32 n = d[3 * k];
        if (n == 0) {
            continue;
        }
        ends += fmt::format("{}{} {:.0f}% (light {:.4f}, at {:.2f} m)", ends.empty() ? "" : ", ",
                            Ends[k], 100.0 * n / d[18], d[3 * k + 1] / 4096.0 / n,
                            d[3 * k + 2] / 64.0 / n);
    }
    std::printf("  indirect over %u frames: %s; written on average %.4f\n", d[18], ends.c_str(),
                d[19] / 4096.0 / d[18]);
    ReportGameFog({f(1), f(2), f(3)}, camera);
}

// Prints the game's fog at `point`: the final combine's formulas (as WATER_SURFACE applies them)
// with the rows of the first material class that has any fog. The pixel's own class (G-buffer
// 0's alpha) is not known here, so a pixel of a class with rows of its own is reported with
// that first class's fog. The line gives the share of the pixel each fog replaces and the
// colour it puts there, `colour x (1 + blend (lum - 1))` with lum the pixel's lit luminance.
void RtBounce::ReportGameFog(const std::array<float, 3>& point,
                             const std::array<float, 3>& camera) const {
    const size_t classes = fog_table_cpu.size() / FogClassFloats;
    if (classes == 0) {
        std::printf("  the game's fog here: the table is not read back yet\n");
        return;
    }
    const float* table = fog_table_cpu.data();
    size_t base = 0;
    bool any = false;
    for (size_t c = 0; c < classes; ++c) {
        const float* e = table + c * FogClassFloats;
        if (e[8] > 0.0f || e[12] > 0.0f) {
            base = c * FogClassFloats;
            any = true;
            break;
        }
    }
    if (!any) {
        std::printf("  the game's fog here: none (no class with fog in the table)\n");
        return;
    }
    const float* colour1 = table + base + 4;
    const float* dist = table + base + 8;
    const float* height = table + base + 12;
    const float* colour2 = table + base + 16;
    const float dx = point[0] - camera[0], dy = point[1] - camera[1], dz = point[2] - camera[2];
    const float horizontal = std::sqrt(dx * dx + dz * dz);
    const float dist_fog =
        std::clamp(dist[0] * (1.0f - std::exp2(-(horizontal - dist[1]) * dist[2])), 0.0f, 1.0f);
    const float height_fog = std::clamp(
        height[0] * std::clamp(height[2] * (dy + height[3] - height[1]), 0.0f, 1.0f), 0.0f, 1.0f);
    std::printf("  the game's fog here (class %zu, %.1f m out, %.1f m up): distance fog %.3f "
                "(amount %.3f from %.1f m, density %.4f; colour (%.3f %.3f %.3f) x (1 + %.2f "
                "(lum - 1))), height fog %.3f (amount %.3f; colour (%.3f %.3f %.3f) x (1 + %.2f "
                "(lum - 1)))\n",
                base / FogClassFloats, horizontal, dy, dist_fog, dist[0], dist[1], dist[2], colour1[0],
                colour1[1], colour1[2], colour1[3], height_fog, height[0], colour2[0], colour2[1],
                colour2[2], colour2[3]);
}

// The GI probe since the last report (rt_bounce.comp's Probe* slots of the stats).
void RtBounce::ReportProbe(u32 x, u32 y) {
    std::array<u32, 64> now{};
    std::memcpy(now.data(), stats->mapped, sizeof(now));
    std::array<u32, 64> d{};
    for (size_t k = 0; k < d.size(); ++k) {
        d[k] = now[k] - probe_last[k];
    }
    const bool first = !probe_started;
    probe_started = true;
    probe_last = now;
    // Path-traced specular at the probed pixel against the game's (rt_bounce.comp FINAL PATH,
    // stats[82-88]): the value written, and the game's specular light there before the
    // overwrite. This sits before the cells' early return because the cell passes do not run
    // under path tracing.
    const auto* st = static_cast<const u32*>(stats->mapped);
    if (st[88] != probe_spec_count) {
        probe_spec_count = st[88];
        float v[6];
        std::memcpy(v, st + 82, sizeof(v));
        std::printf("RT path: probe specular ours (%.4f %.4f %.4f) vs the game's "
                    "(%.4f %.4f %.4f)\n",
                    v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    // The diffuse pair (stats[164-170]): the value written against the game's baked light it
    // replaces at the pixel.
    if (st[170] != probe_diffuse_count) {
        probe_diffuse_count = st[170];
        float v[6];
        std::memcpy(v, st + 164, sizeof(v));
        const auto lum = [](const float* c) {
            return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        };
        std::printf("RT path: probe diffuse ours (%.4f %.4f %.4f) vs the game's baked (%.4f %.4f "
                    "%.4f): ours x %.2f\n",
                    v[0], v[1], v[2], v[3], v[4], v[5], lum(v) / std::max(lum(v + 3), 1e-5f));
    }
    if (first || d[16] == 0 || d[38] == 0 || d[40] == 0) {
        return;
    }
    const auto fixed = [](u32 v, u32 n) { return n ? v / 4096.0 / n : 0.0; };
    float cell[4];
    std::memcpy(cell, &now[45], sizeof(cell));
    std::printf("RT GI: probe (%u, %u) %.1f m, facing (%.2f %.2f %.2f): bounce traced %.4f, "
                "filtered %.4f, AO %.2f, added %.4f; the game's diffuse light %.4f\n",
                x, y, cell[3], cell[0], cell[1], cell[2], fixed(d[37], d[38]),
                fixed(d[41], d[40]), fixed(d[42], d[40]), fixed(d[44], d[40]),
                fixed(d[43], d[40]));
    static constexpr const char* kinds[5] = {"sky", "picture", "cache", "direct", "nothing"};
    std::string line;
    char buf[160];
    for (u32 k = 0; k < 5; ++k) {
        const u32 n = d[17 + 3 * k];
        if (n == 0) {
            continue;
        }
        std::snprintf(buf, sizeof(buf), "%s%s %.0f%% (%.4f each, %.4f of the bounce, %.1f m)",
                      line.empty() ? "" : ", ", kinds[k], 100.0 * n / d[16],
                      fixed(d[18 + 3 * k], n), fixed(d[18 + 3 * k], d[16]),
                      d[19 + 3 * k] / 64.0 / n);
        line += buf;
    }
    const u32 cache_hits = d[17 + 3 * 2], direct_hits = d[17 + 3 * 3];
    std::printf("RT GI: probe rays (%u): %s; characters %.0f%% (%.4f of the bounce); cache: "
                "light there %.4f x albedo %.2f; direct: light there %.4f\n",
                d[16], line.c_str(), 100.0 * d[32] / d[16], fixed(d[33], d[16]),
                fixed(d[34], cache_hits), fixed(d[35], cache_hits), fixed(d[36], direct_hits));
}

// The lamps known in this area with the glow EYE learned for them (docs/RT_SHADOWS.md,
// "Lamps off screen, lamp glow"): position, light radius and colour, the glow's brightness and
// size, the picture's brightness at its core and around it, and frames seen bright.
void RtBounce::ReportLampGlow() {
    if (!glow_read_pending || !scheduler.IsFree(glow_read_tick)) {
        return;
    }
    glow_read_pending = false;
    if (!BbPtLog::Detailed()) {
        return;
    }
    const auto* g = static_cast<const float*>(glow_readback->mapped);
    const auto lum = [](const float* c) {
        return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    };
    u32 learned = 0, glowing = 0;
    for (size_t i = 0; i < known_lamps.size(); ++i) {
        const float* e = g + 12 * i;
        learned += e[3] > 0.0f ? 1 : 0;
        glowing += e[3] > 0.0f && lum(e) > 0.0f ? 1 : 0;
    }
    std::printf("RT lamps: glow: %zu lamps known, %u seen on screen, %u with a glow\n",
                known_lamps.size(), learned, glowing);
    for (size_t i = 0; i < known_lamps.size(); ++i) {
        const auto& l = known_lamps[i];
        const float* e = g + 12 * i;
        std::printf("RT lamps:   %zu at (%.2f %.2f %.2f) radius %.2f m colour (%.2f %.2f %.2f): "
                    "glow %s %.3f, %.2f m, offset (%.2f %.2f %.2f); picture core %.3f around "
                    "%.3f; bright %0.f frames\n",
                    i, l.position_k[0], l.position_k[1], l.position_k[2],
                    l.position_k[3] > 0.0f ? 1.0f / std::sqrt(l.position_k[3]) : 0.0f,
                    l.colour[0], l.colour[1], l.colour[2], e[3] > 0.0f ? "seen" : "never seen",
                    lum(e), e[4], e[8], e[9], e[10], e[5], e[6], e[7]);
    }
}

// The NaN guards' counts (docs/RT_SHADOWS.md, "NaN guards"; rt_bounce.comp NanCounts). Logs a
// line when any count grew, checked every 60 records, at most 300 lines.
void RtBounce::ReportNans() {
    if (!stats || records < next_nan_check || nan_lines >= 300) {
        return;
    }
    next_nan_check = records + 60;
    std::array<u32, NanSites> now{};
    std::memcpy(now.data(), static_cast<const u32*>(stats->mapped) + NanCounts, sizeof(now));
    if (now == nan_reported) {
        return;
    }
    static constexpr std::array<const char*, NanSites> Names{
        "cache direct", "cache sky",       "cache picture", "cache reads",
        "cache hits",   "cache restarted", "path direct",   "path indirect",
        "path specular", "reflection rays", "reflection out", "final"};
    std::string counts, grew;
    for (u32 i = 0; i < NanSites; ++i) {
        char item[64];
        std::snprintf(item, sizeof(item), "%s%s %u", i ? ", " : "", Names[i], now[i]);
        counts += item;
        if (now[i] != nan_reported[i]) {
            std::snprintf(item, sizeof(item), "%s%s +%u", grew.empty() ? "" : ", ", Names[i],
                          now[i] - nan_reported[i]);
            grew += item;
        }
    }
    std::printf("RT NaN guards: non-finite light replaced by 0 (frame %llu): new %s; since the "
                "start %s\n",
                (unsigned long long)records, grew.c_str(), counts.c_str());
    nan_reported = now;
    if (++nan_lines == 300) {
        std::printf("RT NaN guards: log full, quiet from here\n");
    }
}

std::array<float, 3> RtBounce::GameSkyColour() const {
    std::array<float, 3> c = SkyLight;
    if (gi_sky_map_used && stats) {
        std::memcpy(c.data(), static_cast<const u32*>(stats->mapped) + 132, sizeof(c));
    }
    const float brightest = std::max({c[0], c[1], c[2]});
    if (!(brightest > 1e-6f)) {
        return {1.0f, 1.0f, 1.0f};
    }
    return {c[0] / brightest, c[1] / brightest, c[2] / brightest};
}

// The sky map by azimuth (docs/RT_SHADOWS.md, "The sky by direction"). Per column (32, azimuth
// around +y): the average luminance of the seen directions in the upper half, beside the
// moon's column (from the G-buffer sun vector). Per row: the brightest and darkest seen
// direction.
void RtBounce::ReportSkyMap() {
    if (!sky_read_pending || !scheduler.IsFree(sky_read_tick)) {
        return;
    }
    sky_read_pending = false;
    if (!BbPtLog::Detailed()) {
        return;
    }
    const auto* map = static_cast<const float*>(sky_readback->mapped);
    const auto lum = [](const float* c) {
        return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    };
    constexpr float Pi = 3.14159265f;
    const auto& s = recorded_sun;
    const float moon_u = std::atan2(s[2], s[0]) * (0.5f / Pi) + 0.5f;
    const int moon_column = std::clamp(int(moon_u * float(SkyWidth)), 0, int(SkyWidth) - 1);
    const float moon_elevation = std::asin(std::clamp(s[1], -1.0f, 1.0f)) * 180.0f / Pi;
    const int moon_row =
        std::clamp(int((0.5f - 0.5f * s[1]) * float(SkyHeight)), 0, int(SkyHeight) - 1);
    std::string profile;
    float best = -1.0f, worst = 1e30f;
    int best_column = -1, worst_column = -1;
    for (int c = 0; c < int(SkyWidth); ++c) {
        float sum = 0.0f;
        int n = 0;
        for (int r = 0; r < int(SkyHeight) / 2; ++r) {
            const float* bin = map + 4 * (r * int(SkyWidth) + c);
            if (bin[3] > 0.0f) {
                sum += lum(bin);
                ++n;
            }
        }
        char item[16];
        if (n == 0) {
            std::snprintf(item, sizeof(item), " -");
        } else {
            const float v = sum / float(n);
            std::snprintf(item, sizeof(item), " %.3f", v);
            if (v > best) {
                best = v;
                best_column = c;
            }
            if (v < worst) {
                worst = v;
                worst_column = c;
            }
        }
        profile += item;
    }
    const auto azimuth = [](int column) {
        return ((float(column) + 0.5f) / float(SkyWidth) - 0.5f) * 360.0f;
    };
    std::printf("RT sky: by azimuth (upper half, seen directions, 32 columns from -180 deg):%s\n",
                profile.c_str());
    const float* moon_bin = map + 4 * (moon_row * int(SkyWidth) + moon_column);
    std::printf("RT sky: moon at azimuth %.0f deg (column %d), elevation %.0f deg (row %d, its "
                "direction %s %.3f); brightest column %d (azimuth %.0f, %.3f), darkest column %d "
                "(azimuth %.0f, %.3f), ratio %.2f\n",
                azimuth(moon_column), moon_column, moon_elevation, moon_row,
                moon_bin[3] > 0.0f ? "seen" : "not seen", lum(moon_bin), best_column,
                best_column >= 0 ? azimuth(best_column) : 0.0f, best, worst_column,
                worst_column >= 0 ? azimuth(worst_column) : 0.0f, worst,
                worst > 0.0f ? best / worst : 0.0f);
    std::string rows;
    for (int r = 0; r < int(SkyHeight); ++r) {
        float hi = -1.0f, lo = 1e30f;
        int seen = 0;
        for (int c = 0; c < int(SkyWidth); ++c) {
            const float* bin = map + 4 * (r * int(SkyWidth) + c);
            if (bin[3] > 0.0f) {
                hi = std::max(hi, lum(bin));
                lo = std::min(lo, lum(bin));
                ++seen;
            }
        }
        char item[48];
        if (seen) {
            std::snprintf(item, sizeof(item), " %d:%d %.3f-%.3f", r, seen, lo, hi);
        } else {
            std::snprintf(item, sizeof(item), " %d:0", r);
        }
        rows += item;
    }
    std::printf("RT sky: rows from the top (row:directions seen min-max):%s\n", rows.c_str());
}

void RtBounce::CaptureScene(VideoCore::ImageId scene_id, VideoCore::ImageId depth_id,
                            bool eye_on) {
    ++eye_capture_calls;
    if (!eye_on) {
        automatic_exposure_active = false;
    }
    if (!recorded) {
        ++eye_capture_stale;
    }
    if (!depth_id) {
        ++eye_capture_no_depth;
    }
    if (problem || !recorded || !scene_id || !depth_id || !scene || !scene_full ||
        !capture_pipeline) {
        return;
    }
    ++eye_captures;
    recorded = false; // once a frame
    water_color_batch = {};
    ReportSkyMap();
    ReportLampGlow();
    const auto depth_at = scene_images.Describe(depth_id);
    const auto colour_at = scene_images.Describe(scene_id);
    auto& depth = *depth_at.image;
    auto& colour = *colour_at.image;
    const auto depth_format = depth.info.pixel_format;
    const u32 width = depth_at.width, height = depth_at.height;
    const bool fits =
        (depth_format == vk::Format::eD32Sfloat || depth_format == vk::Format::eD32SfloatS8Uint) &&
        colour.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
        colour_at.width == width && colour_at.height == height && width == recorded_width &&
        height == recorded_height;
    if (!fits) {
        if (!scene_warned) {
            scene_warned = true;
            std::printf("RT GI: picture skipped (scene %s %ux%u, depth %s %ux%u, bounce %ux%u)\n",
                        vk::to_string(colour.info.pixel_format).c_str(), colour.info.size.width,
                        colour.info.size.height, vk::to_string(depth_format).c_str(), width,
                        height, recorded_width, recorded_height);
        }
        scene_valid = false;
        return;
    }
    if (eye_unmeasured >= EyeUnmeasuredFrames) {
        automatic_exposure_active = false;
    }
    eye_unmeasured = 0;
    const RtProfileScope profile{"RT GI picture"};
    scheduler.EndRendering();
    const RtSceneImage depth_bound =
        scene_images.Bind(depth_id, depth_format, vk::ImageAspectFlagBits::eDepth, std::nullopt,
                          vk::AccessFlagBits2::eShaderRead);
    const RtSceneImage colour_bound =
        scene_images.Bind(scene_id, vk::Format::eR16G16B16A16Sfloat,
                          vk::ImageAspectFlagBits::eColor, std::nullopt,
                          vk::AccessFlagBits2::eShaderRead);
    const vk::ImageView depth_view = depth_bound.view, colour_view = colour_bound.view;
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    // This frame's trace has read the last picture; the frame data was written before it.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    // The sky map is cleared on first use and starts over in a new area.
    const bool sky = sky_pipeline && sky_map && sky_accum;
    bool sky_reset = false;
    if (sky && !sky_cleared) {
        cmdbuf.fillBuffer(sky_map->buffer, 0, VK_WHOLE_SIZE, 0);
        cmdbuf.fillBuffer(sky_accum->buffer, 0, VK_WHOLE_SIZE, 0);
        const vk::MemoryBarrier2 cleared{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &cleared});
        sky_cleared = true;
        sky_generation = recorded_generation;
    } else if (sky && sky_generation != recorded_generation) {
        sky_reset = true;
        sky_generation = recorded_generation;
    }
    const vk::DescriptorBufferInfo frame_info{frame_buffer->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo scene_info{scene->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo scene_full_info{scene_full->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo sky_accum_info{sky ? sky_accum->buffer : scene->buffer, 0,
                                                  VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo eye_partials_info{eye_partials->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo colour_info{.imageView = colour_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const std::array writes = {
        vk::WriteDescriptorSet{.dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &frame_info},
        vk::WriteDescriptorSet{.dstBinding = 1,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &depth_info},
        vk::WriteDescriptorSet{.dstBinding = 9,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &scene_info},
        vk::WriteDescriptorSet{.dstBinding = 11,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &colour_info},
        vk::WriteDescriptorSet{.dstBinding = 25,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &sky_accum_info},
        vk::WriteDescriptorSet{.dstBinding = 27,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &scene_full_info},
        vk::WriteDescriptorSet{.dstBinding = 42,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &eye_partials_info},
    };
    const u32 half_width = (width + 1) / 2, half_height = (height + 1) / 2;
    const u32 eye_groups = ((half_width + 7) / 8) * ((half_height + 7) / 8);
    const bool measure_fade = RtTuning::RadianceCache && records_since_start < CacheFadeRecords;
    const PassPush capture_push{.spacing = int(measure_fade), .sky_samples = sky ? 1 : 0};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *capture_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *capture_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*capture_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(capture_push), &capture_push);
    cmdbuf.dispatch((half_width + 7) / 8, (half_height + 7) / 8, 1);
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});

    // The sky map: eases in this frame's samples and refills the map that lookups read.
    if (sky) {
        const vk::DescriptorBufferInfo stats_info{stats->buffer, 0, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo sky_map_info{sky_map->buffer, 0, VK_WHOLE_SIZE};
        const std::array sky_writes = {
            writes[0],
            vk::WriteDescriptorSet{.dstBinding = 10,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &stats_info},
            vk::WriteDescriptorSet{.dstBinding = 24,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &sky_map_info},
            writes[4],
        };
        const PassPush push{.no_history = sky_reset ? 1 : 0};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *sky_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *sky_pipeline_layout, 0,
                                    sky_writes);
        cmdbuf.pushConstants(*sky_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch(1, 1, 1);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
        // Reads the whole map back for the log, about every 600 captures.
        if (!sky_read_pending && records >= next_sky_read) {
            if (!sky_readback) {
                sky_readback = RtBuffer::Create(instance, (2 * SkyBins + 1) * 16,
                                                vk::BufferUsageFlagBits::eTransferDst,
                                                RtBuffer::Memory::Readback);
            }
            if (sky_readback) {
                const vk::MemoryBarrier2 to_copy{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_copy});
                cmdbuf.copyBuffer(sky_map->buffer, sky_readback->buffer,
                                  vk::BufferCopy{0, 0, (2 * SkyBins + 1) * 16});
                const vk::MemoryBarrier2 to_host{
                    .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                    .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
                sky_read_tick = scheduler.CurrentTick();
                sky_read_pending = true;
                next_sky_read = records + 600;
            }
        }
        if (sky_reset) {
            std::printf("RT reflect: sky map started over (new area)\n");
        }
    }

    // Learn lamp glow in every capture and measure the fade only during cache startup.
    {
        const vk::DescriptorBufferInfo eye_info{eye->buffer, 0, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo glow_info{lamp_glow->buffer, 0, VK_WHOLE_SIZE};
        const bool effects = pre_effects && pre_effects_frame == recorded_frame;
        const vk::DescriptorBufferInfo pre_info{effects ? pre_effects->buffer : scene->buffer, 0,
                                                VK_WHOLE_SIZE};
        const std::array eye_writes = {
            writes[0],
            writes[2],
            vk::WriteDescriptorSet{.dstBinding = 12,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &eye_info},
            vk::WriteDescriptorSet{.dstBinding = 31,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &glow_info},
            vk::WriteDescriptorSet{.dstBinding = 32,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &pre_info},
            writes[6],
        };
        const EyePush push{effects ? 1.0f : 0.0f, measure_fade ? eye_groups : 0u,
                           (half_width + 7) / 8};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *eye_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *eye_pipeline_layout, 0,
                                    eye_writes);
        cmdbuf.pushConstants(*eye_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch(1, 1, 1);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
        // Reads the lamps' glow back for the log, about every 600 captures.
        if (!glow_read_pending && records >= next_glow_read) {
            const vk::MemoryBarrier2 to_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_copy});
            cmdbuf.copyBuffer(lamp_glow->buffer, glow_readback->buffer,
                              vk::BufferCopy{0, 0, MaxLights * 48});
            const vk::MemoryBarrier2 to_host{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
            glow_read_tick = scheduler.CurrentTick();
            glow_read_pending = true;
            next_glow_read = records + 600;
        }
    }
    ++captures;
    if (BbPtLog::Detailed() && sky && captures % 300 == 2) {
        // The last update's values, read back a frame or more later.
        const u32* st = static_cast<const u32*>(stats->mapped);
        float average[3];
        std::memcpy(average, st + 52, sizeof(average));
        const float luminance = 0.2126f * average[0] + 0.7152f * average[1] + 0.0722f * average[2];
        std::printf("RT reflect: sky map: %u of %u directions seen, their average (%.3f %.3f %.3f) "
                    "luminance %.3f; the GI's uniform sky %.3f\n",
                    st[55], SkyBins, average[0], average[1], average[2], luminance, recorded_sky);
    }

    scene_valid = true;
    scene_frame = recorded_frame;
    scene_view = recorded_view;
    scene_proj = recorded_proj;
    scene_jitter = recorded_jitter;
    scene_width = width;
    scene_height = height;
    scene_captured_this_frame = true;
    scene_images.Release(depth_bound);
    scene_images.Release(colour_bound);
}

void RtBounce::CapturePreEffects(VideoCore::ImageId scene_id) {
    if (problem || !recorded || !scene_id || !pre_effects || !pre_effects_pipeline) {
        return;
    }
    const auto colour_at = scene_images.Describe(scene_id);
    if (colour_at.image->info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        colour_at.width != recorded_width || colour_at.height != recorded_height) {
        return;
    }
    const RtProfileScope profile{"RT lamp glow: picture before effects"};
    scheduler.EndRendering();
    const RtSceneImage colour_bound =
        scene_images.Bind(scene_id, vk::Format::eR16G16B16A16Sfloat,
                          vk::ImageAspectFlagBits::eColor, std::nullopt,
                          vk::AccessFlagBits2::eShaderRead);
    const vk::ImageView colour_view = colour_bound.view;
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::DescriptorBufferInfo frame_info{frame_buffer->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo pre_info{pre_effects->buffer, 0, VK_WHOLE_SIZE};
    const vk::DescriptorImageInfo colour_info{.imageView = colour_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const std::array writes = {
        vk::WriteDescriptorSet{.dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &frame_info},
        vk::WriteDescriptorSet{.dstBinding = 11,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &colour_info},
        vk::WriteDescriptorSet{.dstBinding = 32,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &pre_info},
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pre_effects_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pre_effects_pipeline_layout, 0,
                                writes);
    const u32 half_width = (recorded_width + 1) / 2, half_height = (recorded_height + 1) / 2;
    cmdbuf.dispatch((half_width + 7) / 8, (half_height + 7) / 8, 1);
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    scene_images.Release(colour_bound);
    pre_effects_frame = recorded_frame;
}

bool RtBounce::WaterSurface() {
    static const bool on = [] {
        const auto& s = BbSettings::Get();
        return s.rt_water && s.rt_reflect;
    }();
    return on;
}

bool RtBounce::WaterSurfaceShown() {
    const auto& s = BbSettings::Get();
    return WaterSurface() && s.rt_water && s.rt_reflect;
}

void RtBounce::NoteWaterUnshaded(const char* reason) {
    if (water_unshaded_logs >= 60) {
        return;
    }
    ++water_unshaded_logs;
    std::printf("RT water: the water left unshaded (raw surface on screen): %s (last Record "
                "frame %u, %llu shaded so far)%s\n",
                reason, recorded_frame, (unsigned long long)water_surface_frames,
                water_unshaded_logs == 60 ? " - no more of these" : "");
}

// Size of the fog table's copy: 256 material classes of 6 vec4 rows (RtBaked::FogTableFloats).
static constexpr u64 FogTableCopyBytes = 256 * 24 * sizeof(float);

bool RtBounce::EnsureFogTable() {
    if (fog_table_gpu) {
        return true;
    }
    fog_table_gpu = RtBuffer::Create(instance, FogTableCopyBytes,
                                     vk::BufferUsageFlagBits::eTransferDst,
                                     RtBuffer::Memory::Device);
    if (!fog_table_gpu) {
        return false;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.fillBuffer(fog_table_gpu->buffer, 0, VK_WHOLE_SIZE, 0);
    const vk::MemoryBarrier2 filled{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &filled});
    return true;
}

// Publishes the game's fog for the menu's "Start from the game's fog" and "Floor from the
// game's height fog": the rows of the first material class that has any of each. The distance
// fog's falloff is 2^-x and the far haze's is e^-x, so the density is multiplied by ln 2. The
// height fog is `amount x saturate(rate x (y - height))` with y counted from the camera's
// height in the row: where it falls with height (rate < 0) it begins at `height` and is whole
// 1 / -rate m below, which is published as that depth and how far under the camera it lies.
void RtBounce::PublishGameFog() const {
    auto& settings = BbSettings::Get();
    const size_t classes = fog_table_cpu.size() / FogClassFloats;
    float floor_amount = 0.0f;
    for (size_t c = 0; c < classes && floor_amount <= 0.0f; ++c) {
        const float* height = fog_table_cpu.data() + c * FogClassFloats + 12;
        if (height[0] > 0.0f && height[2] < -1e-5f) {
            const float span = -1.0f / height[2];
            settings.rt_fog_game_floor_span = span;
            settings.rt_fog_game_floor_under = height[3] - (height[1] - span);
            floor_amount = std::clamp(height[0], 0.0f, 1.0f);
        }
    }
    settings.rt_fog_game_floor_amount = floor_amount;
    for (size_t c = 0; c < classes; ++c) {
        const float* distance = fog_table_cpu.data() + c * FogClassFloats + 8;
        if (distance[0] > 0.0f) {
            settings.rt_fog_game_amount = std::clamp(distance[0], 0.0f, 1.0f);
            settings.rt_fog_game_start = std::max(distance[1], 0.0f);
            settings.rt_fog_game_density = std::max(distance[2], 0.0f) * 0.6931472f;
            return;
        }
    }
    settings.rt_fog_game_amount = 0.0f;
}

vk::Buffer RtBounce::NoteFogTable(vk::Buffer buffer, u64 offset, u64 bytes) {
    if (problem || !buffer || !bytes) {
        return {};
    }
    scheduler.EndRendering();
    if (!EnsureFogTable()) {
        return {};
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const u64 copied = std::min<u64>(bytes, FogTableCopyBytes);
    cmdbuf.copyBuffer(buffer, fog_table_gpu->buffer, vk::BufferCopy{offset, 0, copied});
    // The readback copy for the fog probe and the menu, skipped while the last one is in flight.
    if (!fog_table_readback) {
        fog_table_readback = RtBuffer::Create(instance, FogTableCopyBytes,
                                              vk::BufferUsageFlagBits::eTransferDst,
                                              RtBuffer::Memory::Readback);
    }
    const bool readback =
        fog_table_readback && (!fog_table_readback_tick || scheduler.IsFree(fog_table_readback_tick));
    if (readback) {
        // The last readback has finished: take its values before this copy overwrites them.
        if (fog_table_readback_tick) {
            const size_t floats = copied / sizeof(float);
            const auto* mapped = static_cast<const float*>(fog_table_readback->mapped);
            fog_table_cpu.assign(mapped, mapped + floats);
            PublishGameFog();
        }
        cmdbuf.copyBuffer(buffer, fog_table_readback->buffer, vk::BufferCopy{offset, 0, copied});
        fog_table_readback_tick = scheduler.CurrentTick();
    }
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                        (readback ? vk::PipelineStageFlagBits2::eHost
                                  : vk::PipelineStageFlagBits2::eNone),
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                         (readback ? vk::AccessFlagBits2::eHostRead : vk::AccessFlagBits2::eNone),
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    return ScaleGameFog(buffer, offset, bytes);
}

// Scales the game's own fog by game_fog_scale ("The game's own fog", per area). The game's
// table is copied whole into a separate buffer, rt_fog_scale.comp multiplies the distance and
// height fog amounts in the copy (row 2.x and row 3.x of each class), and the copy is bound to
// the final combine in the table's place (Rasterizer::BindBuffers). The game's own buffer is
// never written. The amounts must come from the table this draw binds, not from a readback:
// the game binds two different fog tables in one place. Returns the copy to bind, or null to
// bind the table as it is.
vk::Buffer RtBounce::ScaleGameFog(vk::Buffer buffer, u64 offset, u64 bytes) {
    const bool scaling = game_fog_scale < 0.999f && fog_scale_pipeline;
    if (scaling != fog_scaled_last || (scaling && game_fog_scale != fog_logged_scale)) {
        std::printf("RT fog: the game's own fog x %.2f (%s)\n", scaling ? game_fog_scale : 1.0f,
                    scaling ? "its table's fog amounts scaled in a copy bound to the combine"
                            : "its table bound as it is");
        fog_logged_scale = scaling ? game_fog_scale : 1.0f;
    }
    fog_scaled_last = scaling;
    fog_table_scaled_bound = false;
    if (!scaling) {
        return {};
    }
    const u32 classes =
        u32(std::min<u64>(bytes / (FogClassFloats * sizeof(float)), FogTableClasses));
    if (classes == 0) {
        return {}; // not even one class bound: nothing to scale
    }
    if (!fog_table_scaled || fog_table_scaled_bytes < bytes) {
        if (fog_table_scaled) {
            // The last frame's combine may still read the old copy; free it once that is done.
            scheduler.DeferOperation(
                [old = std::shared_ptr<RtBuffer>(std::move(fog_table_scaled))] {});
        }
        fog_table_scaled = RtBuffer::Create(instance, bytes,
                                            vk::BufferUsageFlagBits::eTransferDst |
                                                vk::BufferUsageFlagBits::eStorageBuffer,
                                            RtBuffer::Memory::Device);
        fog_table_scaled_bytes = fog_table_scaled ? bytes : 0;
        if (!fog_table_scaled) {
            return {};
        }
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    // The last frame's combine read the copy and the copies above read the table; this
    // frame's copy waits for both.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    cmdbuf.copyBuffer(buffer, fog_table_scaled->buffer, vk::BufferCopy{offset, 0, bytes});
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
    const vk::DescriptorBufferInfo table_info{fog_table_scaled->buffer, 0, bytes};
    const vk::WriteDescriptorSet write{.dstBinding = 0,
                                       .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageBuffer,
                                       .pBufferInfo = &table_info};
    const FogScalePush push{.scale = game_fog_scale, .classes = classes};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fog_scale_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *fog_scale_pipeline_layout, 0,
                                write);
    cmdbuf.pushConstants(*fog_scale_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((classes + 63) / 64, 1, 1);
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    fog_table_scaled_bound = true;
    return fog_table_scaled->buffer;
}

vk::Buffer RtBounce::CombineFogTable() const {
    return fog_table_scaled_bound ? fog_table_scaled->buffer : fog_table_gpu->buffer;
}

bool RtBounce::ReserveSpecularHit(u32 width, u32 height) {
    if (spec_hit && spec_hit_width == width && spec_hit_height == height) {
        return true;
    }
    if (spec_hit) {
        // A frame in flight, and its DLSS pass, may still use the previous image.
        scheduler.DeferOperation(
            [image = std::make_shared<VideoCore::UniqueImage>(std::move(spec_hit)),
             view = std::make_shared<vk::UniqueImageView>(std::move(spec_hit_view))] {
                view->reset();
            });
    }
    spec_hit_width = spec_hit_height = 0;
    constexpr auto format = vk::Format::eR16Sfloat;
    spec_hit = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
    if (!spec_hit.TryCreate(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        })) {
        std::printf("RT reflect: off (no memory for the specular hit distance, %ux%u)\n", width,
                    height);
        return false;
    }
    spec_hit_view = Check(instance.GetDevice().createImageViewUnique({
        .image = vk::Image(spec_hit),
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    spec_hit_width = width;
    spec_hit_height = height;
    return true;
}

Dlss::Resource RtBounce::SpecularHitDistance() const noexcept {
    if (!spec_hit_written) {
        return {};
    }
    return {vk::Image(spec_hit),             *spec_hit_view, vk::Format::eR16Sfloat,
            vk::ImageAspectFlagBits::eColor, spec_hit_width, spec_hit_height};
}

bool RtBounce::CopyWaterLayer(VideoCore::ImageId picture_id, bool after) {
    const RtProfileScope profile{"RT water: the layer under it"};
    return CopyWaterPicture(picture_id, water_layer[after ? 1 : 0], after);
}

static bool WaterViewBlendsShoreline(int view) {
    return view == 0 || view == 5 || view == 6;
}

#ifndef BB_PT_PUBLIC
static constexpr s32 WaterFullColor = 8;
#endif
static constexpr s32 WaterOriginalTintFade = 16;

bool RtBounce::ReserveWaterColor(u32 width, u32 height) {
    if (water_color_view && width == water_color_width && height == water_color_height) {
        return true;
    }
    constexpr auto required = vk::FormatFeatureFlagBits::eColorAttachment |
                              vk::FormatFeatureFlagBits::eSampledImage;
    const auto supported = instance.GetPhysicalDevice().getFormatProperties(WaterColorFormat);
    if ((supported.optimalTilingFeatures & required) != required) {
        return false;
    }
    if (water_color) {
        scheduler.Finish();
        water_color_view.reset();
        water_color.Destroy();
    }
    water_color_layout = vk::ImageLayout::eUndefined;
    const auto device = instance.GetDevice();
    water_color = VideoCore::UniqueImage(device, instance.GetAllocator());
    if (!water_color.TryCreate(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = WaterColorFormat,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        })) {
        return false;
    }
    auto [result, view] = device.createImageViewUnique({
        .image = vk::Image(water_color),
        .viewType = vk::ImageViewType::e2D,
        .format = WaterColorFormat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    });
    if (result != vk::Result::eSuccess) {
        water_color.Destroy();
        return false;
    }
    water_color_view = std::move(view);
    water_color_width = width;
    water_color_height = height;
    return true;
}

vk::ImageView RtBounce::WaterColorAttachment(VideoCore::ImageId picture_id, bool eligible,
                                             u32 width, u32 height) {
    if (!water_color_batch.target) {
        return {};
    }
    // A draw without a matching tint output invalidates the second attachment for the batch.
    if (!eligible || problem || !recorded || !late.water_ready ||
        picture_id != water_color_batch.target || water_color_batch.frame != frame_index ||
        !width || !height ||
        width != recorded_width || height != recorded_height) {
        water_color_batch = {};
        return {};
    }
    if (!water_color_batch.wrote && !ReserveWaterColor(width, height)) {
        water_color_batch = {};
        return {};
    }
    water_color_batch.wrote = true;
    return water_color_view.get();
}

void RtBounce::PrepareWaterColorDraw() {
    // Keep adjacent draws in one render pass. A new pass must see prior writes, including
    // when a pixel capture separated two draws on the same surface.
    scheduler.EndRendering();
    const bool reused = water_color_layout == vk::ImageLayout::eGeneral;
    const vk::ImageMemoryBarrier2 to_draw{
        .srcStageMask = reused ? vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                    vk::PipelineStageFlagBits2::eComputeShader
                               : vk::PipelineStageFlags2{},
        .srcAccessMask = reused ? vk::AccessFlagBits2::eColorAttachmentWrite |
                                     vk::AccessFlagBits2::eShaderSampledRead
                                : vk::AccessFlags2{},
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                         vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = water_color_layout,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image(water_color),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    scheduler.CommandBuffer().pipelineBarrier2(
        {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_draw});
    water_color_layout = vk::ImageLayout::eGeneral;
}

void RtBounce::CopyWaterShoreline(VideoCore::ImageId picture_id, bool after_layer_copied) {
    water_shoreline_copy = nullptr;
    water_shoreline_target = {};
    const auto& settings = BbSettings::Get();
    water_color_batch = {};
    // Keep the requested tint options fixed until this batch is shaded.
#ifdef BB_PT_PUBLIC
    constexpr s32 flags = WaterOriginalTintFade;
#else
    const s32 flags = (settings.rt_water_full_color ? WaterFullColor : 0) |
                      (settings.rt_water_original_tint_fade ? WaterOriginalTintFade : 0);
#endif
    if (flags && picture_id && !problem && recorded && late.water_ready &&
        water_surface_pipeline && water_albedo) {
        water_color_batch = {.target = picture_id, .frame = frame_index, .flags = flags};
    }
    if (!WaterViewBlendsShoreline(std::clamp(settings.rt_water_debug.load(), 0, 6)) ||
        problem || !recorded || !late.water_ready || !water_surface_pipeline || !water_albedo ||
        !picture_id) {
        return;
    }
    const auto picture_at = scene_images.Describe(picture_id);
    if (!(picture_at.image->usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        return;
    }
    if (after_layer_copied) {
        water_shoreline_copy = &water_layer[1];
    } else {
        const RtProfileScope profile{"RT water: shoreline scene"};
        if (CopyWaterPicture(picture_id, water_shoreline, false)) {
            water_shoreline_copy = &water_shoreline;
        }
    }
    if (water_shoreline_copy) {
        water_shoreline_target = picture_id;
    }
}

bool RtBounce::CopyWaterPicture(VideoCore::ImageId picture_id, WaterLayerCopy& copy,
                                bool after_layer) {
    if (problem || !recorded || !picture_id) {
        return false;
    }
    const auto picture_at = scene_images.Describe(picture_id);
    const u32 width = picture_at.width, height = picture_at.height;
    if (picture_at.image->info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        width != recorded_width || height != recorded_height) {
        return false;
    }
    if (!copy.image || copy.width != width || copy.height != height) {
        if (copy.image) {
            scheduler.Finish();
        }
        copy.image = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
        copy.image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        copy.width = width;
        copy.height = height;
        copy.layout = vk::ImageLayout::eUndefined;
        if (after_layer) {
            std::printf("RT water: the game's layer under the water (ps %08x) is kept: the "
                        "picture before and after it copied, %ux%u\n",
                        WaterLayerShader, width, height);
        }
    }
    scheduler.EndRendering();
    const RtSceneImage picture =
        scene_images.Bind(picture_id, vk::Format::eR16G16B16A16Sfloat,
                          vk::ImageAspectFlagBits::eColor, std::nullopt,
                          vk::AccessFlagBits2::eTransferRead, vk::PipelineStageFlagBits2::eTransfer);
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 to_dst{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = copy.layout,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .image = vk::Image(copy.image),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    const vk::ImageCopy region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .extent = {width, height, 1},
    };
    cmdbuf.copyImage(picture.image, vk::ImageLayout::eGeneral, vk::Image(copy.image),
                     vk::ImageLayout::eTransferDstOptimal, region);
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = vk::Image(copy.image),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    copy.layout = vk::ImageLayout::eGeneral;
    copy.frame = frame_index;
    scene_images.Release(picture);
    return true;
}

void RtBounce::ShadeWaterSurface(VideoCore::ImageId picture_id,
                                 const Dlss::Resource& albedo_guide) {
    const auto* shoreline_copy = std::exchange(water_shoreline_copy, nullptr);
    const auto shoreline_target = std::exchange(water_shoreline_target, VideoCore::ImageId{});
    const auto tint_batch = std::exchange(water_color_batch, WaterColorBatch{});
    if (problem || !recorded || !late.water_ready || !picture_id || !water_surface_pipeline) {
        NoteWaterUnshaded(problem             ? "RT problem"
                          : !recorded         ? "no Record this frame (or the capture ran first)"
                          : !late.water_ready ? "no traced water inputs this frame"
                          : !picture_id       ? "no picture"
                                              : "no surface pipeline");
        return;
    }
    const auto picture_at = scene_images.Describe(picture_id);
    auto& picture = *picture_at.image;
    const bool fits = picture.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                      picture_at.width == recorded_width && picture_at.height == recorded_height &&
                      bool(picture.usage_flags & vk::ImageUsageFlagBits::eStorage);
    if (fits != water_surface_logged) {
        water_surface_logged = fits;
        std::printf("RT water: the game's water draws' picture (%s %ux%u, storage %d) %s\n",
                    vk::to_string(picture.info.pixel_format).c_str(), picture.info.size.width,
                    picture.info.size.height,
                    int(bool(picture.usage_flags & vk::ImageUsageFlagBits::eStorage)),
                    fits ? "shaded as a path-traced surface" : "kept (does not fit)");
    }
    if (!fits) {
        NoteWaterUnshaded("the picture does not fit");
        return;
    }
    if (!water_albedo) {
        NoteWaterUnshaded("no albedo copy");
        return;
    }
    const RtProfileScope profile{"RT water: surface"};
    scheduler.EndRendering();
    // Binding 42: the game's fog table as the combine applied it (NoteFogTable; zero rows
    // before the first combine). With "The game's own fog" turned down this is the scaled
    // copy, so the water gets the same fog as the rest of the picture.
    if (!EnsureFogTable()) {
        NoteWaterUnshaded("no fog table buffer");
        return;
    }
    const bool water_guides = albedo_guide.view && albedo_guide.width == recorded_width &&
                              albedo_guide.height == recorded_height;
    // The game's layer under the water, when this frame drew one (CopyWaterLayer).
    const bool layer = std::ranges::all_of(water_layer, [&](const WaterLayerCopy& copy) {
        return copy.image && copy.frame == frame_index && copy.width == recorded_width &&
               copy.height == recorded_height;
    });
    const auto& settings = BbSettings::Get();
    const int water_view = std::clamp(settings.rt_water_debug.load(), 0, 6);
    const bool shoreline = WaterViewBlendsShoreline(water_view) && shoreline_copy &&
                           shoreline_target == picture_id &&
                           shoreline_copy->frame == frame_index &&
                           shoreline_copy->width == picture_at.width &&
                           shoreline_copy->height == picture_at.height;
    LatePass pass;
    const bool use_water_color = tint_batch.wrote && tint_batch.target == picture_id &&
                                 tint_batch.frame == frame_index && water_color_view &&
                                 water_color_width == picture_at.width &&
                                 water_color_height == picture_at.height;
    const s32 water_color_flags = use_water_color ? tint_batch.flags : 0;
    BeginLatePass(pass, 7, 1);
    BindLateBuffer(pass, 42, {CombineFogTable(), 0, VK_WHOLE_SIZE});
    // Bindings 78 and 77: the picture before and after the layer's draws. Without them the
    // albedo copy stands in and is never read.
    for (u32 i = 0; i < 2; ++i) {
        pass.views.push_back(Check(instance.GetDevice().createImageView({
            .image = layer ? vk::Image(water_layer[i].image) : vk::Image(water_albedo),
            .viewType = vk::ImageViewType::e2D,
            .format = layer ? vk::Format::eR16G16B16A16Sfloat : vk::Format::eR8G8B8A8Srgb,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        })));
        pass.image_infos.push_back(
            {.imageView = pass.views.back(), .imageLayout = vk::ImageLayout::eGeneral});
        pass.writes.push_back({.dstBinding = i == 0 ? 78u : 77u,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &pass.image_infos.back()});
    }
    pass.views.push_back(Check(instance.GetDevice().createImageView({
        .image = shoreline ? vk::Image(shoreline_copy->image) : vk::Image(water_albedo),
        .viewType = vk::ImageViewType::e2D,
        .format = shoreline ? vk::Format::eR16G16B16A16Sfloat : vk::Format::eR8G8B8A8Srgb,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    })));
    pass.image_infos.push_back(
        {.imageView = pass.views.back(), .imageLayout = vk::ImageLayout::eGeneral});
    pass.writes.push_back({.dstBinding = 80,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eSampledImage,
                           .pImageInfo = &pass.image_infos.back()});
    // The shoreline's sampled view provides a valid placeholder when the tint is unused.
    pass.image_infos.push_back(use_water_color ? vk::DescriptorImageInfo{
                                                    .imageView = *water_color_view,
                                                    .imageLayout = vk::ImageLayout::eGeneral}
                                               : pass.image_infos.back());
    pass.writes.push_back({.dstBinding = 85,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eSampledImage,
                           .pImageInfo = &pass.image_infos.back()});
    BindLateImage(pass, 41, picture_id, vk::Format::eR16G16B16A16Sfloat,
                  vk::ImageAspectFlagBits::eColor, true);
    // Binding 76: the diffuse albedo guide. Without one the picture stands in, untouched.
    pass.image_infos.push_back(
        water_guides ? vk::DescriptorImageInfo{.imageView = albedo_guide.view,
                                               .imageLayout = vk::ImageLayout::eGeneral}
                     : pass.image_infos.back());
    pass.writes.push_back({.dstBinding = 76,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eStorageImage,
                           .pImageInfo = &pass.image_infos.back()});
    // Binding 73: the specular hit distance. late.water_ready means Record's REFLECT_FINAL wrote it.
    pass.image_infos.push_back(
        {.imageView = *spec_hit_view, .imageLayout = vk::ImageLayout::eGeneral});
    pass.writes.push_back({.dstBinding = 73,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eStorageImage,
                           .pImageInfo = &pass.image_infos.back()});
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    if (water_guides) {
        // The albedo guide is rewritten in place (General layout; its last barrier covered
        // reads).
        const vk::MemoryBarrier2 to_write{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_write});
    }
    if (use_water_color) {
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk::Image(water_color),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    }
    auto surface_pass = *water_surface_pipeline;
#ifdef BB_SHARC
    if (late.shared_cache) {
        surface_pass = *sharc.water.pipeline;
    }
#endif
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, surface_pass);
    BindLateDescriptors(pass, cmdbuf, *water_surface_pipeline_layout, *water_surface_layout,
                        water_surface_pool_sizes);
    const PassPush push{.reflect_bounces = s32(std::clamp(late.reflect_bounces, 1u, 4u)),
                        .mirror_opaque = water_view,
                        .water_reflectivity = RtTuning::WaterReflectivity,
                        .water_guides = (water_guides ? 1 : 0) | (layer ? 2 : 0) |
                                        (shoreline ? 4 : 0) | water_color_flags,
                        .water_layer_light = RtTuning::WaterLayerLight};
    cmdbuf.pushConstants(*water_surface_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((recorded_width + 7) / 8, (recorded_height + 7) / 8, 1);
#ifndef BB_PT_PUBLIC
    if ((water_color_flags & WaterFullColor) && !water_color_logged) {
        std::printf("RT water: full-precision tint consumed (%ux%u)\n", recorded_width,
                    recorded_height);
        water_color_logged = true;
    }
    if ((water_color_flags & WaterOriginalTintFade) && !water_tint_fade_logged) {
        std::printf("RT water: original tint fade active (%ux%u)\n", recorded_width,
                    recorded_height);
        water_tint_fade_logged = true;
    }
#endif
    // The picture is drawn over and read by the game's later passes.
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    EndLatePass(pass);
    ++water_surface_frames;
}

void RtBounce::BeginLatePass(LatePass& pass, size_t extra_images, size_t extra_buffers) {
    pass.views.reserve(late.images.size() + 1 + extra_images);
    pass.image_infos.reserve(late.images.size() + 1 + extra_images);
    pass.buffer_infos.reserve(extra_buffers);
    for (const auto& [binding, info] : late.buffers) {
        pass.writes.push_back({.dstBinding = binding,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &info});
    }
    for (const auto& [binding, info] : late.samplers) {
        pass.writes.push_back({.dstBinding = binding,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                               .pImageInfo = &info});
    }
    for (const auto& image : late.images) {
        BindLateImage(pass, image.binding, image.id, image.format, image.aspect, image.storage);
    }
    // Binding 2: Record's copy of the G-buffer albedo, already in eGeneral. By now the game has
    // reused the albedo target's memory.
    if (late.water_ready && water_albedo) {
        pass.views.push_back(Check(instance.GetDevice().createImageView({
            .image = vk::Image(water_albedo),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Srgb,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        })));
        pass.image_infos.push_back(
            {.imageView = pass.views.back(), .imageLayout = vk::ImageLayout::eGeneral});
        pass.writes.push_back({.dstBinding = 2,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &pass.image_infos.back()});
    }
    pass.tlas_info = {.accelerationStructureCount = 1, .pAccelerationStructures = &late.tlas};
    pass.writes.push_back({.pNext = &pass.tlas_info,
                           .dstBinding = 3,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eAccelerationStructureKHR});
}

void RtBounce::BindLateImage(LatePass& pass, u32 binding, VideoCore::ImageId id,
                             vk::Format format, vk::ImageAspectFlags aspect, bool storage) {
    const RtSceneImage image = scene_images.Bind(
        id, format, aspect,
        storage ? std::optional{vk::ImageUsageFlags{vk::ImageUsageFlagBits::eStorage}}
                : std::nullopt,
        storage ? vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite
                : vk::AccessFlagBits2::eShaderRead);
    if (!image.proxy) {
        pass.views.push_back(image.view); // made here: EndLatePass destroys it
    }
    pass.image_infos.push_back({.imageView = image.view, .imageLayout = vk::ImageLayout::eGeneral});
    pass.writes.push_back({.dstBinding = binding,
                           .descriptorCount = 1,
                           .descriptorType = storage ? vk::DescriptorType::eStorageImage
                                                     : vk::DescriptorType::eSampledImage,
                           .pImageInfo = &pass.image_infos.back()});
}

void RtBounce::BindLateBuffer(LatePass& pass, u32 binding,
                              const vk::DescriptorBufferInfo& info) {
    // The writes point at the infos, so the list must not move: BeginLatePass reserved it.
    ASSERT_MSG(pass.buffer_infos.size() < pass.buffer_infos.capacity(),
               "BindLateBuffer: binding {} is past the {} buffers BeginLatePass reserved",
               binding, pass.buffer_infos.capacity());
    pass.buffer_infos.push_back(info);
    pass.writes.push_back({.dstBinding = binding,
                           .descriptorCount = 1,
                           .descriptorType = vk::DescriptorType::eStorageBuffer,
                           .pBufferInfo = &pass.buffer_infos.back()});
}

void RtBounce::BindLateDescriptors(LatePass& pass, vk::CommandBuffer cmdbuf,
                                   vk::PipelineLayout pipeline_layout,
                                   vk::DescriptorSetLayout set_layout,
                                   std::span<const vk::DescriptorPoolSize> pool_sizes) {
    if (pool_sizes.empty()) {
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pipeline_layout, 0,
                                    pass.writes);
        return;
    }
    if (pass.descriptor_pool) {
        return;
    }
    const auto device = instance.GetDevice();
    pass.descriptor_pool = Check(device.createDescriptorPoolUnique({
        .maxSets = 1,
        .poolSizeCount = u32(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    }));
    const auto set = Check(device.allocateDescriptorSets({
        .descriptorPool = *pass.descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout,
    })).front();
    for (auto& write : pass.writes) {
        write.dstSet = set;
    }
    device.updateDescriptorSets(pass.writes, {});
    cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout, 0, set, {});
}

void RtBounce::EndLatePass(LatePass& pass) {
    // Keep the descriptor set and its views alive until the GPU finishes this pass.
    scheduler.DeferOperation([device = instance.GetDevice(), views = std::move(pass.views),
                              pool = std::move(pass.descriptor_pool)]() mutable {
        pool.reset();
        for (const auto view : views) {
            device.destroyImageView(view);
        }
    });
}

void RtBounce::ReportFogProbe(const std::array<s32, 2>& pixel) {
    constexpr u32 FogProbeFrames = 60;
    const auto* st = static_cast<const u32*>(stats->mapped); // a few frames late
    std::array<u32, FogProbeCounts> now{};
    std::memcpy(now.data(), st + StatsFogProbe, sizeof(now));
    std::array<u32, MistProbeWords> mist_now{};
    std::memcpy(mist_now.data(), st + StatsMistProbe, sizeof(mist_now));
    const bool same = pixel == fog_probe_pixel;
    fog_probe_pixel = pixel;
    if (pixel[0] < 0 || !same) {
        fog_probe_read = now;
        fog_probe_sums = {};
        mist_probe_read = mist_now;
        mist_probe_sums = {};
        fog_probe_frames = 0;
        return;
    }
    for (u32 k = 0; k < FogProbeCounts; ++k) {
        fog_probe_sums[k] += u32(now[k] - fog_probe_read[k]);
    }
    fog_probe_read = now;
    for (u32 k = 0; k < MistProbeWords; ++k) {
        mist_probe_sums[k] += u32(mist_now[k] - mist_probe_read[k]);
    }
    mist_probe_read = mist_now;
    if (++fog_probe_frames < FogProbeFrames) {
        return;
    }
    const std::array<u64, FogProbeCounts> sums = std::exchange(fog_probe_sums, {});
    const std::array<u64, MistProbeWords> mist = std::exchange(mist_probe_sums, {});
    const double frames = double(std::exchange(fog_probe_frames, 0u));
    const auto got = [&](u32 word) { return std::bit_cast<float>(st[StatsFogProbe + word]); };
    const float scatter = got(13), through = got(14), picture = got(15), distance = got(16),
                haze = got(17);
    std::printf("RT fog probe: pixel (%d %d), %s: the fog's cells add %.5f and the far haze "
                "%.5f to a picture of %.5f, and let %.1f%% of it through\n",
                pixel[0], pixel[1],
                distance > 0.0f ? fmt::format("{:.2f} m away", distance).c_str() : "the sky",
                scatter, haze, picture, 100.0f * through);
    if (sums[0] == 0) {
        std::printf("  no cell of its column took a sample in front of it\n");
        return;
    }
    // The froxels rest every other frame once settled: a frame's counts cover a share of the
    // column, the length sampled over the length of the froxels' fog on the pixel's ray.
    const double sampled = double(sums[9]) / 1024.0 / frames;
    const double covered = got(18) > 0.0f ? std::clamp(sampled / double(got(18)), 0.01, 1.0) : 1.0;
    // A light's sum as the light it adds to the pixel (luminance x 2^24: FogProbeLight).
    const auto adds = [&](u32 word) { return double(sums[word]) / 16777216.0 / frames / covered; };
    const double air = adds(2), moon = adds(3), lamps = adds(4), windows = adds(5);
    const double all = air + moon + lamps + windows;
    std::printf("  its column: %.1f cells sampled a frame in front of it (%.0f%% of its "
                "length), %.1f with fog, mean density %.5f/m\n",
                double(sums[0]) / frames, 100.0 * covered, double(sums[1]) / frames,
                sums[9] > 0 ? double(sums[10]) / 1048576.0 / (double(sums[9]) / 1024.0) : 0.0);
    const auto share = [&](double part) { return all > 0.0 ? 100.0 * part / all : 0.0; };
    std::printf("  the cells' samples add %.5f: the air's light %.5f (%.0f%%), the moon's %.5f "
                "(%.0f%%), the lamps' %.5f (%.0f%%), the window lights' %.5f (%.0f%%)\n",
                all, air, share(air), moon, share(moon), lamps, share(lamps), windows,
                share(windows));
    if (air > 0.0) {
        std::printf("  the air's light: %.0f%% of it is the picture's mean light (%.4f now) "
                    "standing in where the light volume knows little\n",
                    100.0 * adds(11) / air, std::max(particle_mean, 0.0f));
    }
    if (sums[7] == 0) {
        std::printf("  the moon: no rays sent (no moon here, or Fog moon light 0)\n");
    } else {
        std::printf("  the moon: %.1f rays a frame, %.1f%% came through; with nothing in its "
                    "way it would add %.5f\n",
                    double(sums[7]) / frames, 100.0 * double(sums[8]) / double(sums[7]), adds(6));
    }
    if (const double open = adds(12); open > 0.0) {
        std::printf("  the window lights: with nothing standing in their beams they would add "
                    "%.5f; things in the beams stop %.0f%% of that\n",
                    open, 100.0 * std::clamp(1.0 - windows / open, 0.0, 1.0));
    }
    // The ground mist's optical depths (x 2^20) and what is weighted by them (x 2^16), as
    // rt_bounce.comp's StatsMistProbe has them.
    if (const double both = double(mist[0] + mist[1]); both > 0.0) {
        constexpr double MistProbeLift = 4.0, MistProbeDrop = 256.0;
        const auto depth = [&](u32 word) {
            return double(mist[word]) / 1048576.0 / frames / covered;
        };
        const auto mean = [&](u32 word) { return double(mist[word]) * 16.0 / both; };
        std::printf("  the ground mist on its ray: optical depth %.3f before its wisps and the "
                    "flow thin it, and %.3f more that surfaces hide; about %.1f m away, %+.2f m "
                    "over its ground, which lies %.1f m under the camera\n",
                    depth(0), depth(1), mean(2), mean(3) - MistProbeLift,
                    mean(4) - MistProbeDrop);
    } else {
        std::printf("  the ground mist: none on its ray\n");
    }
}

// Return how many frames the newly available statistics cover. The GPU writes only the
// reporting counters here. Probes and everything used to render the picture keep binding 10.
u32 RtBounce::BeginFogCounters(vk::CommandBuffer cmd, const Options::Fog& fog, bool air,
                               bool flow, bool mist) {
    auto& c = fog_counters;
    if (c.area != fog.area || c.air != air || c.flow != flow || c.mist != mist ||
        c.slow != fog.slow_offscreen_light || c.physics_area != fog.physics_area) {
        c.area = fog.area;
        c.air = air;
        c.flow = flow;
        c.mist = mist;
        c.slow = fog.slow_offscreen_light;
        c.physics_area = fog.physics_area;
        // Retain the tick until the copy completes, but discard results for the old grid.
        c.frames = c.pending = 0;
        c.totals = {};
        fog_flow_moving_read = fog_flow_still_read = fog_mist_held_read = 0;
        fog_air_read = {};
        fog_mist_columns_read = {};
        fog_air_sums = {};
        fog_flow_moving = fog_flow_still = 0;
        fog_flow_fastest = fog_flow_furthest = fog_flow_highest = fog_flow_stirred = 0.0f;
        fog_air_frames = fog_flow_samples = fog_mist_frames = 0;
    }
    // ApplyFog orders this clear after the previous copy and before the simulation.
    if (!c.frames) {
        cmd.fillBuffer(fog_params->buffer, FogCounterOffset, VK_WHOLE_SIZE, 0);
    }
    if (!c.tick || !scheduler.IsFree(c.tick)) {
        return 0;
    }
    c.tick = 0;
    const u32 frames = std::exchange(c.pending, 0u);
    if (frames) {
        const auto* data = static_cast<const u32*>(c.readback->mapped);
        // Preserve the running-count deltas and peak resets used by the legacy reports.
        for (u32 i : {StatsFlowMoving, StatsFlowStill, StatsMistColumns, StatsMistColumns + 1,
                      StatsMistColumns + 2, StatsMistHeld}) {
            c.totals[i] += data[i];
        }
        for (u32 i = StatsFogAir; i < StatsFogAir + FogAirWords; ++i) {
            c.totals[i] += data[i];
        }
        for (u32 i : {StatsFlowFastest, StatsFlowFurthest, StatsFlowLifted, StatsFlowStirred,
                      StatsMistDeepest}) {
            c.totals[i] = std::max(c.totals[i], data[i]);
        }
    }
    return frames;
}

void RtBounce::EndFogCounters(vk::CommandBuffer cmd) {
    auto& c = fog_counters;
    constexpr u32 batch_frames = 30;
    if (!c.readback || ++c.frames < batch_frames || c.tick) {
        return;
    }
    // The final fog barrier makes the counters available for transfer. Copy the span from
    // airflow through ambient lighting only. No CPU access until this submission retires.
    constexpr u64 offset = StatsFogFlow * sizeof(u32);
    constexpr u64 bytes = (StatsFogAir + FogAirWords - StatsFogFlow) * sizeof(u32);
    cmd.copyBuffer(fog_params->buffer, c.readback->buffer,
                   vk::BufferCopy{FogCounterOffset + offset, offset, bytes});
    const vk::MemoryBarrier2 ready{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &ready});
    c.pending = std::exchange(c.frames, 0u);
    c.tick = scheduler.CurrentTick();
}

void RtBounce::ApplyFog(VideoCore::ImageId picture_id) {
    const Options::Fog& fog = fog_options;
    if (problem || !recorded || !picture_id || !fog_volume_pipeline ||
        !fog_apply_pipeline || !fog_tiles_pipeline || !fog.on) {
        return;
    }
    const auto picture_at = scene_images.Describe(picture_id);
    auto& picture = *picture_at.image;
    const bool fits = picture.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                      picture_at.width == recorded_width && picture_at.height == recorded_height &&
                      bool(picture.usage_flags & vk::ImageUsageFlagBits::eStorage);
    if (fits != fog_logged) {
        fog_logged = fits;
        std::printf("RT fog: the final combine's picture (%s %ux%u, storage %d) %s\n",
                    vk::to_string(picture.info.pixel_format).c_str(), picture.info.size.width,
                    picture.info.size.height,
                    int(bool(picture.usage_flags & vk::ImageUsageFlagBits::eStorage)),
                    fits ? "takes the volumetric fog" : "kept (does not fit)");
    }
    if (!fits) {
        return;
    }
    const float everywhere = fog.source == 1 ? 0.0f : fog.density;
    const float puffs = fog.source == 0 ? 0.0f : fog.puff_density;
    const float smoke = FogRelitActive(fog) ? fog.smoke_amount : 0.0f; // relit smoke's own fog
    const float level = fog.area != 0 ? fog.level_density : 0.0f; // the mist hints' mist
    if (std::max({everywhere, puffs, smoke, level}) <= 0.0f && fog.far_haze.density <= 0.0f) {
        return; // no fog in this area: nothing to apply, the game's sprites stay
    }
    // Remake the froxel buffers when the picture size or fog resolution changes the grid.
    const FogGrid froxel_grid = FogGridFor(recorded_width, recorded_height, fog.quality);
    const u32 tile = froxel_grid.tile;
    const std::array<u32, 3>& grid = froxel_grid.size;
    const float far_depth = std::max(fog.distance, FogNear * 4.0f);
    const u32 near_layer_pairs = fog.pair_near_layers ? FogNearLayerPairs(grid[2], fog.distance) : 0;
    const u64 froxels = u64(grid[0]) * grid[1] * grid[2];
    if (grid != fog_grid || !fog_froxels[0] || !fog_froxels[1] || !fog_ages[0] || !fog_ages[1] ||
        !fog_integrated || !fog_tiles || !fog_params || !fog_light) {
        if (fog_froxels[0]) {
            scheduler.Finish(); // the last frame's passes may still read them
        }
        for (auto& half : fog_froxels) {
            half = RtBuffer::Create(instance, froxels * 16, {}, RtBuffer::Memory::Device);
        }
        for (auto& half : fog_ages) {
            half = RtBuffer::Create(instance, froxels * 4, {}, RtBuffer::Memory::Device);
        }
        fog_integrated = RtBuffer::Create(instance, froxels * 16, {}, RtBuffer::Memory::Device);
        fog_light = RtBuffer::Create(instance, froxels * 16, {}, RtBuffer::Memory::Device);
        if (!fog_shade) { // (without it the fog casts no shadow on itself)
            fog_shade = RtBuffer::Create(instance, FogShadeBytes, {}, RtBuffer::Memory::Device);
        }
        fog_tiles = RtBuffer::Create(instance, u64(grid[0]) * grid[1] * 16, {},
                                     RtBuffer::Memory::Device);
        if (!fog_params) {
            // Reserve a separate counter range so the shader never needs a host-write fallback.
            const auto dst = vk::BufferUsageFlagBits::eTransferDst;
            fog_params = RtBuffer::Create(instance, FogCounterOffset + StatsWords * sizeof(u32),
                                          dst | vk::BufferUsageFlagBits::eTransferSrc,
                                          RtBuffer::Memory::Device);
            if (fog_params) {
                fog_counters.readback = RtBuffer::Create(instance, StatsWords * sizeof(u32), dst,
                                                         RtBuffer::Memory::Readback);
                if (!fog_counters.readback) {
                    std::printf("RT fog: counter readback unavailable, skipping reports\n");
                }
            }
        }
        if (!fog_froxels[0] || !fog_froxels[1] || !fog_ages[0] || !fog_ages[1] ||
            !fog_integrated || !fog_tiles || !fog_params || !fog_light) {
            std::printf("RT fog: off (no memory for %llu froxels)\n", (unsigned long long)froxels);
            fog_froxels = {};
            fog_ages = {};
            fog_integrated.reset();
            fog_light.reset();
            fog_tiles.reset();
            fog_grid = {};
            return;
        }
        fog_grid = grid;
        fog_history_valid = false;
        std::printf("RT fog: froxel grid %u x %u x %u (%u px tiles, %.2f-%.0f m), %llu froxels\n",
                    grid[0], grid[1], grid[2], tile, FogNear, fog.distance,
                    (unsigned long long)froxels);
    }
    const RtProfileScope profile{"RT fog"};
    scheduler.EndRendering();
    if (!EnsureFogTable()) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    // The parameters (the wind's clock: seconds since the first frame).
    static const auto start = std::chrono::steady_clock::now();
    const float time = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
    const bool volume = particle_ready && particle_grid;
    // The fog in the sprites' shape (FOG_SHAPE, before the froxels). Last frame's half is still
    // valid when exactly one resolve came between (PARTICLE_VOLUME flips the halves).
    const bool shape = FogShapeActive(fog) && volume && fog_shape_pipeline;
    const bool shape_held = shape && fog_shape_resolve + 1 == particle_resolves;
    // Relit smoke's fog: the same pass's second channel, with halves of its own.
    const bool relit = FogRelitActive(fog) && volume && fog_shape_pipeline;
    const bool relit_held = relit && fog_relit_resolve + 1 == particle_resolves;
    const u32 settle = std::clamp(RtTuning::FogSettle, 1u, 64u); // frames a froxel's history gathers
    const u32 settle_near = std::clamp(RtTuning::FogSettleNear, 1u, settle); // near the camera
    // A settled froxel takes a new sample every other frame (rt_bounce.comp FOG_VOLUME).
    const bool fog_rest = fog.rest;
    // Relit smoke's froxel marks: bound with the volume, when the grid fits their region.
    const bool marks = volume && froxels <= FroxelMarkCapacity;
    // The fog's flow: the air's grid around the camera, in whole world cells. Its buffers (74 MB)
    // are made at first use; without them or its pipeline the fog stays where it is.
    float flow =
        fog.PhysicsActive() && fog_flow_pipeline ? std::clamp(RtTuning::FogFlow, 0.0f, 2.0f) : 0.0f;
    if (flow > 0.0f && !fog_flow_pressure) {
        const auto make = [&](u64 bytes) {
            return RtBuffer::Create(instance, bytes, {}, RtBuffer::Memory::Device);
        };
        fog_flow_velocity = make(FogFlowCellCount * 2 * 16);
        fog_flow_moved = make(FogFlowCellCount * 2 * 16);
        fog_flow_moved_b = make(FogFlowCellCount * 2 * 16);
        fog_flow_solid = make(FogFlowCellCount * 2 * 16);
        fog_flow_pressure = make(FogFlowCellCount * 4 * 4);
        fog_flow_stir = make(FogFlowCellCount * 2 * 16);
        if (!fog_flow_velocity || !fog_flow_moved || !fog_flow_moved_b || !fog_flow_solid ||
            !fog_flow_pressure || !fog_flow_stir) {
            std::printf("RT fog: flow off (no memory for its grid)\n");
            fog_flow_velocity.reset();
            fog_flow_moved.reset();
            fog_flow_moved_b.reset();
            fog_flow_solid.reset();
            fog_flow_pressure.reset();
            fog_flow_stir.reset();
        }
    }
    if (!fog_flow_pressure) {
        flow = 0.0f;
    }
    const auto flow_cells = FogFlowGrid(fog.physics_area);
    const std::array<s32, 3> flow_cells_below{
        s32(flow_cells[0] / 2), FogFlowCellsBelow, s32(flow_cells[2] / 2)};
    // Fog a moving body swept away fills back in over this many seconds (by e).
    const float flow_refill = std::clamp(fog.flow_refill, 0.5f, 60.0f);
    const std::array<float, 3> grid_eye{
        late.eye[0], late.eye[1] + FogCameraOrbit * std::min(late.look_up, 0.0f), late.eye[2]};
    std::array<s32, 4> flow_first{}, flow_shift{};
    float flow_seconds = FogFlowShortestStep;
    const u32 flow_half = fog_flow_half ^ 1u; // the half this frame writes
    if (flow > 0.0f) {
        bool overlaps = true; // the last run's grid and this one's
        for (size_t axis = 0; axis < 3; ++axis) {
            flow_first[axis] =
                s32(std::floor(grid_eye[axis] / FogFlowCellSize)) - flow_cells_below[axis];
            flow_shift[axis] = flow_first[axis] - fog_flow_first[axis];
            overlaps = overlaps && std::abs(flow_shift[axis]) < s32(flow_cells[axis]);
        }
        // Last frame's half is still valid when the flow ran on the previous frame, a moment
        // ago and close by: not across a pause, a load or a camera jump.
        const float since = time - fog_flow_time;
        const bool held = fog_flow_ran && fog_flow_frame + 1 == frame_index && overlaps &&
                          since < FogFlowForgetAfter;
        flow_shift[3] = held ? 1 : 0;
        flow_first[3] = s32(fog_flow_runs % FogFlowSolidEvery);
        flow_seconds = std::clamp(since, FogFlowShortestStep, FogFlowLongestStep);
    }
    // The fog's own shadow: its density grid around the camera, in whole world cells.
    const float self_shadow =
        fog_shade && fog_shade_pipeline ? std::clamp(RtTuning::FogSelfShadow, 0.0f, 4.0f) : 0.0f;
    std::array<s32, 4> shade_first{};
    for (size_t axis = 0; axis < 3; ++axis) {
        shade_first[axis] =
            s32(std::floor(grid_eye[axis] / FogShadeCellSize)) - FogShadeCellsBelow[axis];
    }
    // The air's light: its grid round the camera, in whole world cells. Its buffers are made
    // at its first use (15 MB); without them or its pipeline the ambient light is the mist
    // light volume's. The last run's cells hold while the two grids overlap and it ran a
    // moment ago.
    if (RtTuning::FogAirLight && fog_air_pipeline && !fog_air) {
        fog_air = RtBuffer::Create(instance, FogAirCellCount * 16, {}, RtBuffer::Memory::Device);
        fog_air_state =
            RtBuffer::Create(instance, FogAirCellCount * 2 * 16, {}, RtBuffer::Memory::Device);
        fog_air_due = RtBuffer::Create(instance, 16 + FogAirCellCount * 4,
                                       vk::BufferUsageFlagBits::eIndirectBuffer |
                                           vk::BufferUsageFlagBits::eTransferDst,
                                       RtBuffer::Memory::Device);
        if (!fog_air || !fog_air_state || !fog_air_due) {
            std::printf("RT fog: the air's light off (no memory for its grid)\n");
            fog_air.reset();
            fog_air_state.reset();
            fog_air_due.reset();
        }
        fog_air_ran = false;
    }
    const bool air = RtTuning::FogAirLight && fog_air_pipeline && fog_air && fog_air_state &&
                     fog_air_due;
    const float offscreen_air_interval = fog.slow_offscreen_light ? float(FogAirEveryStable) : 0.0f;
    std::array<s32, 4> air_first{}, air_before{};
    if (air) {
        bool overlaps = fog_air_ran && time - fog_air_time < FogAirForgetAfter;
        for (size_t axis = 0; axis < 3; ++axis) {
            air_first[axis] =
                s32(std::floor(grid_eye[axis] / FogAirCellSize)) - FogAirCellsBelow[axis];
            air_before[axis] = fog_air_first[axis];
            overlaps = overlaps &&
                       std::abs(air_first[axis] - fog_air_first[axis]) < s32(FogAirCells[axis]);
        }
        air_first[3] = 1;
        air_before[3] = overlaps ? 1 : 0;
    } else {
        fog_air_ran = false;
    }
    // The window lights' beam maps, made at their first use (4 MiB). Without them or their
    // pipeline the froxels send a ray toward each window, as before.
    if (RtTuning::FogBeamMaps && fog_beams_pipeline && !fog_beam_map) {
        fog_beam_map = RtBuffer::Create(instance, FogBeamMapBytes, {}, RtBuffer::Memory::Device);
        if (!fog_beam_map) {
            std::printf("RT fog: beam maps off (no memory for them)\n");
        }
    }
    const bool beam_maps = RtTuning::FogBeamMaps && fog_beams_pipeline && fog_beam_map;
    AdvanceFogDrift(fog, time);
    // Gusts (rt_bounce.comp FlowGust): the wide eddies speed up with the wind, the fine ones move
    // at half their speed, and both go faster in air a moving body stirred.
    const float gusts = flow > 0.0f ? std::clamp(fog.flow_gusts, 0.0f, 2.0f) : 0.0f;
    const float gusts_wide =
        gusts * (FogGustStill + FogGustOfWind * std::hypot(fog_drift_wind[0], fog_drift_wind[1]));
    const std::array<float, 4> flow_phase{gusts_wide, 0.5f * gusts_wide, gusts * FogGustStirred,
                                          FogFlowReturn};
    // The ground mist's hint levels: the map around the camera, rebuilt when the levels or the
    // camera's tile change.
    const bool levels = fog.level_density > 0.0f && fog.area != 0;
    mist_levels.Watch(fog.area, late.eye[0], late.eye[2], late.look[0], late.look[1]);
    bool level_map_changed = false;
    if (levels) {
        if (mist_levels_map.empty()) {
            mist_levels_map.resize(MistLevelMapTiles);
        }
        // (reach 0: each tile's own levels only; the GPU spreads the mist over the ground
        // from them, rt_bounce.comp MistMain)
        level_map_changed = mist_levels.Build(fog.area, grid_eye[0], grid_eye[2], 0.0f,
                                              fog.level_count, mist_levels_first,
                                              mist_levels_map) ||
                            !mist_levels_uploaded;
    }
    // The ground mist: the mist hints' mist as a sheet over the ground around the camera
    // (rt_bounce.comp ground_mist). Its buffer is made at first use; without it there is no
    // ground mist. This frame's half is spread from last frame's while that is still valid
    // (same area, previous frame).
    if (levels && fog_shape_pipeline && !fog_ground_mist) {
        fog_ground_mist =
            RtBuffer::Create(instance, FogMistBytes, {}, RtBuffer::Memory::Device);
        fog_mist_held = false;
    }
    const bool ground_mist = levels && fog_shape_pipeline && fog_ground_mist;
    const u32 mist_half = fog_mist_half ^ 1u; // the half this frame writes
    const std::array<s32, 2> mist_first{s32(std::floor(grid_eye[0])) - FogMistCells / 2,
                                        s32(std::floor(grid_eye[2])) - FogMistCells / 2};
    const bool mist_before = ground_mist && fog_mist_held && fog_mist_area == fog.area;
    const Options::Fog::Far& haze = fog.far_haze;
    // Surface and row smoothing are enabled by default for the fog apply pass.
    constexpr int SmoothFogSurfaces = 1;
    constexpr int SmoothFogRows = 4;
#ifndef BB_PT_PUBLIC
    const auto& settings = BbSettings::Get();
    const float fog_smoothing = float((settings.rt_debug_smooth_fog_surfaces ? SmoothFogSurfaces : 0) |
                                      (settings.rt_debug_smooth_fog_rows ? SmoothFogRows : 0));
#else
    constexpr float fog_smoothing = float(SmoothFogSurfaces | SmoothFogRows);
#endif
    FogParams params{
        {std::max(fog.density, 0.0f), std::max(fog.height, 0.1f), fog.wind,
         std::clamp(fog.forward, -0.9f, 0.9f)},
        {std::max(fog.ambient, 0.0f), std::max(fog.sun, 0.0f), std::max(fog.lamps, 0.0f), time},
        {std::clamp(fog.colour[0], 0.0f, 1.0f), std::clamp(fog.colour[1], 0.0f, 1.0f),
         std::clamp(fog.colour[2], 0.0f, 1.0f), std::clamp(fog.window_beam, 0.25f, 32.0f)},
        {grid[0], grid[1], grid[2], tile},
        {FogNear, far_depth, fog_history_valid ? 1.0f : 0.0f,
         float(std::min(fog.view, 5u))},
        {volume ? 1.0f : 0.0f, std::max(particle_mean, 0.0f),
         float(std::min(RtTuning::FogLampRays, 4u)), float(std::min(fog.source, 2u))},
        {std::max(fog.puff_density, 0.0f), shape ? 1.0f : 0.0f,
         std::clamp(fog.shape_fill, 0.01f, 100.0f), std::clamp(fog.mist_height, 0.0f, 8.0f)},
        {fog_shape_window[0], fog_shape_window[1], fog_shape_window[2], shape_held ? 1.0f : 0.0f},
        {float(settle), std::clamp(fog.forward_share, 0.0f, 1.0f),
         std::clamp(fog.near_amount, 0.0f, 8.0f), std::max(fog.near_reach, 0.5f)},
        {std::max(haze.density, 0.0f), std::max(haze.start, 0.0f), std::max(haze.height, 0.0f),
         std::clamp(haze.cover, 0.0f, 1.0f)},
        {std::max(haze.sky, 0.0f), std::max(haze.sun, 0.0f), std::max(haze.lights, 0.0f),
         std::clamp(haze.over_sky, 0.0f, 1.0f)},
        {std::clamp(haze.colour[0], 0.0f, 1.0f), std::clamp(haze.colour[1], 0.0f, 1.0f),
         std::clamp(haze.colour[2], 0.0f, 1.0f), haze.floor},
        {u32(recorded_distant_slots), u32(recorded_distant_slots >> 32), haze.floor_set ? 1u : 0u,
         0u},
        fog_drift,
        {std::clamp(fog.detail, 0.0f, 1.0f),
         (fog.wisp_style == Options::Fog::WispSwirled ? 1.0f : 0.0f) + (fog.worley ? 2.0f : 0.0f) +
             (fog.wisp_style == Options::Fog::WispCurled ? 4.0f : 0.0f),
         std::clamp(fog.mist_detail, 0.0f, 1.0f), std::clamp(fog.mist_detail_size, 1.0f, 16.0f)},
        {std::clamp(fog.stringy, 0.0f, 1.0f), marks ? 1.0f : 0.0f,
         relit ? std::min(fog.smoke_amount, 4.0f) : 0.0f, relit_held ? 1.0f : 0.0f},
        {float(settle_near), FogSettleNearWithin, FogSettleNearUntil, fog_rest ? 1.0f : 0.0f},
        {self_shadow, FogShadeCellSize, fog.light_held ? 1.0f : 0.0f,
         float(RtTuning::FogSettleMoving)},
        shade_first,
        {FogShadeCells[0], FogShadeCells[1], FogShadeCells[2], near_layer_pairs},
        {flow, FogFlowCellSize, flow_seconds, float(flow_half)},
        flow_first,
        flow_shift,
        {flow_cells[0], flow_cells[1], flow_cells[2],
         RtTuning::FogWallsStopWind ? 1u : 0u},
        {fog_drift_wind[0], 0.0f, fog_drift_wind[1], 0.0f},
        {std::clamp(RtTuning::FogFlowPart, 0.0f, 1.0f), flow_refill,
         std::clamp(fog.level_dense, 1.0f, 4.0f), fog_smoothing},
        {std::clamp(fog.level_wind, 0.0f, 2.0f), grid_eye[1] - FogStoreyUnder,
         ground_mist ? 1.0f : 0.0f,
         float(mist_half + (mist_before ? 2u : 0u))},
        flow_phase,
        {mist_first[0], mist_first[1], fog_mist_first[0], fog_mist_first[1]},
        {levels ? std::min(fog.level_density, 1.0f) : 0.0f,
         std::clamp(fog.level_height, 0.05f, 8.0f), RtMistLevels::TileSize,
         float(RtMistLevels::Side)},
        {float(mist_levels_first[0]), float(mist_levels_first[1]),
         std::clamp(fog.level_offset, -4.0f, 4.0f),
         std::clamp(fog.level_reach, 0.0f, RtMistLevels::MaxReach)},
        air_first,
        air_before,
        {FogAirCells[0], FogAirCells[1], FogAirCells[2], FogAirRays},
        {FogAirCellSize, float(FogAirEveryShown), float(FogAirEveryElse), offscreen_air_interval},
        {beam_maps ? 1.0f : 0.0f, float(FogBeamMapSize), std::max(fog.beam_dust, 0.0f), 0.0f},
        {},
        {},
        {}};
    // Punches in the fog (FogPunch): a ball at each recent flash (NoteFlashes) and burst
    // (NoteBursts) and a channel from each muzzle flash to its hit, youngest first. The tuning
    // multiplier scales how much fog each punch removes, how hard it pushes and its size.
    const float shots = flow > 0.0f ? std::clamp(RtTuning::FogFlowShots, 0.0f, 2.0f) : 0.0f;
    const float bursts = flow > 0.0f ? std::clamp(RtTuning::FogFlowBursts, 0.0f, 2.0f) : 0.0f;
    {
        // (NoteBursts drops the old ones each frame; FogPunchShown < FogPunchKeep.)
        const auto now = std::chrono::steady_clock::now();
        const auto since = [](auto from, auto to) {
            return std::max(std::chrono::duration<float>(to - from).count(), 0.0f);
        };
        // The share of a punch's shove and push built up `t` s after it began.
        const auto built = [](float t) { return std::clamp(t / FogPunchShoveFor, 0.0f, 1.0f); };
        u32 n = 0;
        for (auto it = fog_punches.rbegin(); it != fog_punches.rend(); ++it) {
            // A flash punches by its strength and the Gunshots setting. A burst, or a punch
            // that bursts joined, punches at least as hard as the Dust bursts setting.
            const float flash_hard =
                it->burst ? 0.0f
                          : shots * std::clamp(it->strength_used / FogPunchFull, 0.3f, 1.0f);
            const float dust_hard = it->burst || !it->joined.empty() ? bursts : 0.0f;
            const float hard = std::max(flash_hard, dust_hard);
            if (hard <= 0.0f) {
                continue;
            }
            const float size = 0.6f + 0.4f * (flash_hard >= dust_hard ? shots : bursts);
            const auto put = [&](const std::array<float, 4>& a, const std::array<float, 4>& b,
                                 const std::array<float, 4>& r, float age) {
                if (n < FogPunchesMost && age < FogPunchShown) {
                    params.punch[4 * n] = a;
                    params.punch[4 * n + 1] = b;
                    // Age, the share of the fog it removes, how far a ball shoves the fog
                    // around it (times its radius), the speed a channel drags the air (m/s).
                    params.punch[4 * n + 2] = {age, std::min(0.95f, 0.85f * hard), 0.35f * hard,
                                               3.0f * hard};
                    params.punch[4 * n + 3] = r;
                    ++n;
                }
            };
            if (it->shown <= 0.0f) {
                it->shown = it->ball;
                it->shown_at = it->ball_at;
            }
            const float speed = FogPunchHitSpeed * hard;
            const u32 put_before = n;
            const float ball = it->shown * size;
            // A hit's flash sits on the wall: its ball is moved back along the shot by half its
            // radius, so most of it is open air (the wall's cells take no punch of their own).
            const float back = it->hit ? 0.5f * ball : 0.0f;
            const std::array<float, 3>& at = it->shown_at;
            // (gunfire and flying lights punch along their paths only)
            if (!it->gunfire && !it->projectile) {
                put({at[0] - it->push[0] * back, at[1] - it->push[1] * back,
                     at[2] - it->push[2] * back, ball},
                    {it->push[0] * speed, it->push[1] * speed, it->push[2] * speed, 0.0f},
                    {it->sent ? it->sent_radius * size : 0.0f, built(since(it->born, now)),
                     it->sent ? built(since(it->born, it->sent_at)) : 0.0f, 0.0f},
                    since(it->grown, now));
            }
            // A channel to its hit's flash, unless its bullet's streak shows the way.
            if (it->paired && !it->streak) {
                put({it->at[0], it->at[1], it->at[2], FogPunchChannelRadius * size},
                    {it->to[0], it->to[1], it->to[2], 1.0f},
                    {0.0f, built(since(it->paired_at, now)),
                     it->sent ? built(since(it->paired_at, it->sent_at)) : 0.0f, 0.0f},
                    since(it->paired_at, now));
            }
            if (n > put_before) {
                if (!it->sent) {
                    ++fog_punch_first_sent;
                    fog_punch_first_age += since(it->born, now);
                }
                it->sent = true;
                it->sent_at = now;
                it->sent_radius = it->shown;
            }
            // A flying light: the stretch flown since the flow was last sent removes the fog
            // and drags the air along it, once (the path curves, as a thrown object's arc).
            if (it->projectile && Apart(it->streak_sent, it->streak_head) > 0.01f) {
                const float tube =
                    std::clamp(ProjectileTube * it->radius, FogPunchChannelRadius,
                               ProjectileTubeMost) *
                    size;
                const std::array<float, 3>& from = it->streak_sent;
                const std::array<float, 3>& head = it->streak_head;
                const u32 before = n;
                put({from[0], from[1], from[2], tube}, {head[0], head[1], head[2], 1.0f},
                    {0.0f, 1.0f, 0.0f, 0.0f}, 0.0f);
                if (n > before) {
                    it->streak_sent = head;
                }
            }
            // Its bullet's streak: the path flown so far removes the fog (no push), and the
            // stretch flown since the flow was last sent drags the air along it, once.
            if (it->streak) {
                const std::array<float, 3>& head = it->streak_head;
                const float tube = FogPunchChannelRadius * size;
                const float age = since(it->streak_seen, now);
                put({it->at[0], it->at[1], it->at[2], tube}, {head[0], head[1], head[2], 1.0f},
                    {0.0f, 1.0f, 1.0f, 0.0f}, age);
                const std::array<float, 3>& from = it->streak_sent;
                if (Apart(from, head) > 0.01f) {
                    const u32 before = n;
                    put({from[0], from[1], from[2], tube}, {head[0], head[1], head[2], 1.0f},
                        {0.0f, 1.0f, 0.0f, 0.0f}, age);
                    if (n > before) {
                        it->streak_sent = head;
                    }
                }
            }
        }
        params.punches = {float(n), RtTuning::FogPunchSideways ? 1.0f : 0.0f};
        fog_punch_sent_frames += n > 0;
    }
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer |
                        vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderRead |
                         vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const u32 sampled_frames = BeginFogCounters(cmdbuf, fog, air, flow > 0.0f, ground_mist);
    const u64 address = fog_params->address + FogCounterOffset;
    params.counter_address = {u32(address), u32(address >> 32)};
    auto* diagnostics = fog_counters.totals.data();
    cmdbuf.updateBuffer(fog_params->buffer, 0, sizeof(params), &params);
    if (level_map_changed) {
        cmdbuf.updateBuffer(fog_params->buffer, sizeof(params), MistLevelMapBytes,
                            mist_levels_map.data());
        mist_levels_uploaded = true;
    }
    if (air) {
        // The air's due list starts empty (the header: no workgroups, y and z 1, no cells).
        const std::array<u32, 4> due_header{0u, 1u, 1u, 0u};
        cmdbuf.updateBuffer(fog_air_due->buffer, 0, sizeof(due_header), due_header.data());
    }
    const vk::MemoryBarrier2 params_written{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &params_written});

    // The descriptors: Record's kept ones, the picture, the fog's own.
    LatePass pass;
    BeginLatePass(pass, 1, 30); // (the buffer infos stay where they are: reserve them all)
    BindLateImage(pass, 41, picture_id, vk::Format::eR16G16B16A16Sfloat,
                  vk::ImageAspectFlagBits::eColor, true);
    const u32 written = fog_half ^ 1u;
    constexpr u64 HeaderBytes = Shader::ParticleLight::HeaderBytes;
    const vk::DescriptorBufferInfo stand_in{stats->buffer, 0, VK_WHOLE_SIZE};
    BindLateBuffer(pass, 42, {fog_table_gpu->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 43,
                   volume ? vk::DescriptorBufferInfo{particle_grid->buffer, 0, HeaderBytes}
                          : stand_in);
    BindLateBuffer(pass, 44,
                   volume ? vk::DescriptorBufferInfo{particle_grid->buffer,
                                                     HeaderBytes + particle_half * VolumeHalfBytes,
                                                     VolumeHalfBytes}
                          : stand_in);
    BindLateBuffer(pass, 47, {fog_froxels[fog_half]->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 48, {fog_froxels[written]->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 56, {fog_ages[fog_half]->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 57, {fog_ages[written]->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 50, {fog_params->buffer, 0, FogCounterOffset});
    BindLateBuffer(pass, 51,
                   volume ? vk::DescriptorBufferInfo{particle_grid->buffer,
                                                     PresenceHalvesOffset +
                                                         particle_half * PresenceHalfBytes,
                                                     PresenceHalfBytes}
                          : stand_in);
    // FOG_SHAPE: this frame's splats (53) and last frame's presence (55) into this frame's
    // presence (52, which 51 reads).
    const auto presence_half = [&](u32 half) {
        return volume ? vk::DescriptorBufferInfo{particle_grid->buffer,
                                                 PresenceHalvesOffset + half * PresenceHalfBytes,
                                                 PresenceHalfBytes}
                      : stand_in;
    };
    BindLateBuffer(pass, 52, presence_half(particle_half));
    BindLateBuffer(pass, 53,
                   volume ? vk::DescriptorBufferInfo{particle_grid->buffer, PresenceSamplesOffset,
                                                     VolumeHalfBytes}
                          : stand_in);
    BindLateBuffer(pass, 55, presence_half(particle_half ^ 1u));
    BindLateBuffer(pass, 54, {fog_integrated->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 58, {fog_tiles->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 59,
                   marks ? vk::DescriptorBufferInfo{particle_grid->buffer, FroxelMarksOffset,
                                                    FroxelMarksBytes}
                         : stand_in);
    BindLateBuffer(pass, 60, {fog_light->buffer, 0, VK_WHOLE_SIZE});
    BindLateBuffer(pass, 63,
                   fog_shade ? vk::DescriptorBufferInfo{fog_shade->buffer, 0, VK_WHOLE_SIZE}
                             : stand_in);
    const auto flow_buffer = [&](const std::unique_ptr<RtBuffer>& buffer) {
        return buffer ? vk::DescriptorBufferInfo{buffer->buffer, 0, VK_WHOLE_SIZE} : stand_in;
    };
    BindLateBuffer(pass, 64, flow_buffer(fog_flow_velocity));
    BindLateBuffer(pass, 65, flow_buffer(fog_flow_moved));
    BindLateBuffer(pass, 66, flow_buffer(fog_flow_solid));
    BindLateBuffer(pass, 67, flow_buffer(fog_flow_pressure));
    BindLateBuffer(pass, 68, flow_buffer(fog_flow_moved_b));
    BindLateBuffer(pass, 69, flow_buffer(fog_flow_stir));
    BindLateBuffer(pass, 70, flow_buffer(fog_ground_mist));
    BindLateBuffer(pass, 79, flow_buffer(fog_air));
    BindLateBuffer(pass, 80, flow_buffer(fog_air_state));
    BindLateBuffer(pass, 81, flow_buffer(fog_air_due));
    BindLateBuffer(pass, 82, flow_buffer(fog_beam_map));
    // Relit smoke's fog: this frame's (61, written by FOG_SHAPE and read by FOG_VOLUME) and
    // the last run's (62).
    const auto relit_half = [&](u32 half) {
        return volume ? vk::DescriptorBufferInfo{particle_grid->buffer,
                                                 RelitFogHalvesOffset + half * PresenceHalfBytes,
                                                 PresenceHalfBytes}
                      : stand_in;
    };
    BindLateBuffer(pass, 61, relit_half(particle_half));
    BindLateBuffer(pass, 62, relit_half(particle_half ^ 1u));
    runtime.FlushBarriers();
    const PassPush push{.reflect_bounces = s32(std::clamp(late.reflect_bounces, 1u, 4u))};
    const vk::MemoryBarrier2 compute_to_compute{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    // Fog pipelines share compatible layouts, so the descriptor set stays bound across dispatches.
    const auto bind_descriptors = [&](vk::PipelineLayout layout) {
        BindLateDescriptors(pass, cmdbuf, layout, *fog_apply_layout, fog_pool_sizes);
    };
    const auto run = [&](vk::Pipeline pipeline, vk::PipelineLayout layout, u32 x, u32 y) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        bind_descriptors(layout);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        cmdbuf.dispatch((x + 7) / 8, (y + 7) / 8, 1);
    };
    if (ground_mist) {
        // The ground mist: fed under the hint sprites, it flows over the ground from last
        // frame's half into this frame's (step.y is the frame's length in ms).
        const RtProfileScope stage{"RT fog: ground mist"};
        PassPush mist_push = push;
        const float mist_seconds = std::clamp(time - fog_mist_time, 0.001f, 0.05f);
        fog_mist_time = time;
        mist_push.step = {FogShapeStepMist, s32(std::lround(mist_seconds * 1000.0f))};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fog_shape_pipeline);
        bind_descriptors(*fog_shape_pipeline_layout);
        cmdbuf.pushConstants(*fog_shape_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(mist_push), &mist_push);
        cmdbuf.dispatch((FogMistCells + 7) / 8, (FogMistCells + 7) / 8, 1);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
        fog_mist_half = mist_half;
        fog_mist_first = mist_first;
        fog_mist_area = fog.area;
        fog_mist_frames += sampled_frames;
    }
    fog_mist_held = ground_mist;
    if (shape || relit) {
        // This frame's sprites are drawn by now (the scene copy comes after them). Their splats,
        // seen from this frame's camera against this frame's depth, become the mist's presence
        // (in the sprites' shape) and relit smoke's fog.
        const RtProfileScope stage{"RT fog: sprites' shape"};
        auto* st = static_cast<u32*>(stats->mapped); // a few frames late
        fog_shape_read += st[147];
        fog_shape_present += st[148];
        fog_shape_held += st[149];
        fog_shape_full += st[159];
        fog_shape_peak = std::max(fog_shape_peak, std::bit_cast<float>(st[158]));
        st[147] = st[148] = st[149] = st[158] = st[159] = 0;
        ++fog_shape_frames;
        run(*fog_shape_pipeline, *fog_shape_pipeline_layout, VolumeCells[0] * VolumeCells[1],
            VolumeCells[2]);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
        fog_shape_resolve = shape ? particle_resolves : ~0ull;
        fog_relit_resolve = relit ? particle_resolves : ~0ull;
        fog_shape_window = particle_previous; // this frame's window (PARTICLE_VOLUME's)
    }
    {
        const RtProfileScope stage{"RT fog: tiles"};
        run(*fog_tiles_pipeline, *fog_tiles_pipeline_layout, grid[0], grid[1]);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
    }
    if (flow > 0.0f) {
        // One step of the air around the camera: what fills the cells, the moving bodies' reach
        // (spread one axis per dispatch), the flow carried along and pushed by the bodies, then
        // made to go around obstacles (the pressure solve). Runs before the fog's density is
        // read anywhere, since the flow says where the fog has been carried.
        const RtProfileScope stage{"RT fog: flow"};
        auto* st = diagnostics;
        fog_flow_samples += sampled_frames;
        // The two counts keep running and are read as the change since the last read. Zeroing
        // a word the GPU is adding to loses the zero now and then, and the count would then
        // hold every frame since.
        fog_flow_moving +=
            st[StatsFlowMoving] - std::exchange(fog_flow_moving_read, st[StatsFlowMoving]);
        fog_flow_still +=
            st[StatsFlowStill] - std::exchange(fog_flow_still_read, st[StatsFlowStill]);
        const auto take = [&](u32 word) {
            return std::bit_cast<float>(std::exchange(st[word], 0u));
        };
        fog_flow_fastest = std::max(fog_flow_fastest, take(StatsFlowFastest));
        fog_flow_furthest = std::max(fog_flow_furthest, take(StatsFlowFurthest));
        fog_flow_highest = std::max(fog_flow_highest, take(StatsFlowLifted));
        fog_flow_stirred = std::max(fog_flow_stirred, take(StatsFlowStirred));
        ++fog_flow_frames;
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fog_flow_pipeline);
        bind_descriptors(*fog_flow_pipeline_layout);
        PassPush flow_push = push;
        const auto step = [&](s32 flow_stage, s32 iteration) {
            flow_push.step = {flow_stage, iteration};
            cmdbuf.pushConstants(*fog_flow_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(flow_push), &flow_push);
            cmdbuf.dispatch((flow_cells[0] + 7) / 8,
                            (flow_cells[1] * flow_cells[2] + 7) / 8, 1);
            cmdbuf.pipelineBarrier2(
                {.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
        };
        // Each stage gets its own label under BB_GPU_PROFILE.
        {
            const RtProfileScope part{"RT fog: flow 1 bodies (rays)"};
            step(FogFlowStageBodies, 0);
        }
        {
            const RtProfileScope part{"RT fog: flow 2 spread (3 axes)"};
            for (s32 axis = 0; axis < 3; ++axis) {
                step(FogFlowStageSpread, axis);
            }
        }
        {
            const RtProfileScope part{"RT fog: flow 3 advect"};
            step(FogFlowStageAdvect, 0);
        }
        {
            const RtProfileScope part{"RT fog: flow 4 divergence"};
            step(FogFlowStageDivergence, 0);
        }
        {
            const RtProfileScope part{"RT fog: flow 5 pressure (all iterations)"};
            for (s32 iteration = 0; iteration < FogFlowIterations; ++iteration) {
                step(FogFlowStagePressure, iteration);
            }
        }
        {
            const RtProfileScope part{"RT fog: flow 6 project"};
            step(FogFlowStageProject, 0);
        }
        fog_flow_half = flow_half;
        fog_flow_first = {flow_first[0], flow_first[1], flow_first[2]};
        fog_flow_frame = frame_index;
        fog_flow_time = time;
        fog_flow_ran = true;
        ++fog_flow_runs;
    }
    if (self_shadow > 0.0f) {
        // The fog's density around the camera, for the froxels' march toward their lights.
        const RtProfileScope stage{"RT fog: own shadow"};
        run(*fog_shade_pipeline, *fog_shade_pipeline_layout, FogShadeCells[0],
            FogShadeCells[1] * FogShadeCells[2]);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
    }
    if (air) {
        // The light reaching the air round the camera, a ray a cell's turn, for the froxels'
        // ambient light: the scan lists the cells due, then a lane per listed cell.
        const RtProfileScope stage{"RT fog: air's light"};
        auto* st = diagnostics;
        for (u32 k = 0; k < FogAirWords; ++k) {
            fog_air_sums[k] += st[StatsFogAir + k] - std::exchange(fog_air_read[k], st[StatsFogAir + k]);
        }
        fog_air_frames += sampled_frames;
        auto air_pass = *fog_air_pipeline;
#ifdef BB_SHARC
        if (late.shared_cache) {
            air_pass = *sharc.air.pipeline;
        }
#endif
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, air_pass);
        bind_descriptors(*fog_air_pipeline_layout);
        PassPush air_push = push;
        const auto stage_push = [&](s32 air_stage) {
            air_push.step = {air_stage, 0};
            cmdbuf.pushConstants(*fog_air_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(air_push), &air_push);
        };
        stage_push(FogAirStageScan);
        cmdbuf.dispatch((FogAirCells[0] + 7) / 8, (FogAirCells[1] * FogAirCells[2] + 7) / 8, 1);
        const vk::MemoryBarrier2 due_listed{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead |
                             vk::AccessFlagBits2::eShaderRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &due_listed});
        stage_push(FogAirStageRays);
        cmdbuf.dispatchIndirect(fog_air_due->buffer, 0);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
        fog_air_first = {air_first[0], air_first[1], air_first[2]};
        fog_air_time = time;
        fog_air_ran = true;
    }
    if (beam_maps) {
        // Each window light's beam traced into the room, a lane per column of its map, for the
        // froxels below. Slots past the lights in use return at once.
        const RtProfileScope stage{"RT fog: beam maps"};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fog_beams_pipeline);
        bind_descriptors(*fog_beams_pipeline_layout);
        cmdbuf.pushConstants(*fog_beams_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch((FogBeamMapSize + 7) / 8, (FogBeamMapSize + 7) / 8, MaxWindowLights);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
    }
    {
        const RtProfileScope stage{"RT fog: froxels"};
        // Each invocation shades two columns. A near pair uses one row for both layers.
        auto volume = *fog_volume_pipeline;
#ifndef BB_PT_PUBLIC
        if (late.probe[0] < 0 && !hang_probe && !path_test && !path_close_check &&
#ifdef BB_SHARC
            !SharcUsed() && !late.shared_cache &&
#endif
            BbSettings::Get().rt_debug_lean_fog.load()) {
            // Without a probe pixel the volume pass can omit the fog statistics work.
            if (const auto lean = lean_fog_volume.Get(instance.GetDevice(),
                                                       *fog_volume_pipeline_layout,
                                                       RT_BOUNCE_LEAN_FOG_VOLUME_COMP)) {
                volume = lean;
            }
        }
#endif
        run(volume, *fog_volume_pipeline_layout, (grid[0] + 1) / 2,
            grid[1] * (grid[2] - near_layer_pairs));
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
    }
    {
        const RtProfileScope stage{"RT fog: integrate"};
        if (fog.parallel_filter) {
            // Filter each depth layer in parallel, then read that light to integrate each column.
            const auto layout = *fog_integrate_pipeline_layout;
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fog_integrate_pipeline);
            bind_descriptors(layout);
            PassPush integrate_push = push;
            integrate_push.step[0] = 1;
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(integrate_push), &integrate_push);
            cmdbuf.dispatch((grid[0] + 7) / 8, (grid[1] + 7) / 8, grid[2]);
            cmdbuf.pipelineBarrier2(
                {.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
            integrate_push.step[0] = 2;
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(integrate_push), &integrate_push);
            cmdbuf.dispatch((grid[0] + 7) / 8, (grid[1] + 7) / 8, 1);
        } else
        {
            run(*fog_integrate_pipeline, *fog_integrate_pipeline_layout, grid[0], grid[1]);
        }
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &compute_to_compute});
    }
    {
        const RtProfileScope stage{"RT fog: apply"};
        run(*fog_apply_pipeline, *fog_apply_pipeline_layout, recorded_width, recorded_height);
    }
    // The picture goes on to the game's scene copy.
    const vk::MemoryBarrier2 done{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
    EndFogCounters(cmdbuf);
    const float pair_distance = std::isfinite(far_depth) ? far_depth : 0.0f;
    if (fog.pair_near_layers != fog_pairing_logged ||
        (fog.pair_near_layers && (near_layer_pairs != fog_logged_pairs ||
                                 grid[2] != fog_logged_layers ||
                                 pair_distance != fog_logged_pair_distance))) {
        std::printf("RT fog: near layer pairing %s, %u pairs, %u shaded layers of %u (%.2f m far)\n",
                    fog.pair_near_layers ? "on" : "off", near_layer_pairs,
                    grid[2] - near_layer_pairs, grid[2], far_depth);
        fog_pairing_logged = fog.pair_near_layers;
        fog_logged_pairs = near_layer_pairs;
        fog_logged_layers = grid[2];
        fog_logged_pair_distance = pair_distance;
    }
    EndLatePass(pass);
    fog_half = written;
    fog_history_valid = true;
    fog_applied_frame = true;
    {
        auto* st = static_cast<u32*>(stats->mapped); // a few frames late
        fog_beam_one += std::exchange(st[157], 0u);
        fog_beam_more += std::exchange(st[160], 0u);
        for (u32 c = 0; c < 3; ++c) {
            fog_beam_hue[c] += std::exchange(st[161 + c], 0u);
        }
    }
    ReportFogProbe(late.probe);
    if (++fog_log_frames >= FogLogFrames) {
        fog_log_frames = 0;
        if (const u64 beams = fog_beam_one + fog_beam_more; BbPtLog::Detailed() && beams > 0) {
            const double n = double(beams) * 1024.0;
            std::printf("RT fog: window beams: a frame %.0f froxels lit through one tinted "
                        "pane, %.0f through two or more; the beam's colour (%.2f %.2f %.2f) "
                        "(brightest channel 1), x%.1f a pane (Fog window beam; x each "
                        "window's light)\n",
                        double(fog_beam_one) / 600.0, double(fog_beam_more) / 600.0,
                        double(fog_beam_hue[0]) / n, double(fog_beam_hue[1]) / n,
                        double(fog_beam_hue[2]) / n, fog.window_beam);
        }
        fog_beam_one = fog_beam_more = 0;
        fog_beam_hue = {};
        static const char* const sources[] = {"everywhere", "where the game's mist is", "both"};
        if (BbPtLog::Detailed()) {
            std::printf("RT fog: %s, grid %u x %u x %u (%u px tiles); density %.4f/m (puffs "
                        "%.2f/m), "
                        "height %.1f m, wind %.2f m/s, g %.2f (%.0f%% of the light, the rest "
                        "even); ambient x%.2f (%s), sun x%.2f, lamps x%.2f (%u rays), window lights "
                        "by %s (%.4f/m of dust in their beams); far %.0f m; "
                        "x%.2f at the camera, over %.1f m; settles "
                        "over %u frames (%u near the camera); the game's mist sprites %s%s\n",
                        sources[std::min(fog.source, 2u)], grid[0], grid[1], grid[2], tile,
                        fog.density,
                        fog.puff_density, fog.height, fog.wind, fog.forward,
                        100.0f * std::clamp(fog.forward_share, 0.0f, 1.0f), fog.ambient,
                        air ? "the air's rays" : volume ? "the light volume" : "the scene's mean light",
                        fog.sun, fog.lamps, std::min(RtTuning::FogLampRays, 4u),
                        beam_maps ? "their beam maps" : "a ray each", fog.beam_dust, fog.distance,
                        fog.near_amount, fog.near_reach,
                        settle, settle_near,
                        fog.hide_sprites ? "hidden" : "drawn", fog.view != 0 ? ", debug view" : "");
        }
        if (BbPtLog::Detailed() && air && fog_air_frames != 0 && fog_air_sums[0] != 0) {
            const double rays = double(fog_air_sums[0]);
            const auto share = [&](u32 k) { return 100.0 * double(fog_air_sums[k]) / rays; };
            std::printf("RT fog: the air's light (%u x %u x %u cells of %.1f m, the mean of "
                        "%u rays each): %.0f rays a frame (%.0f%% of them from cells in "
                        "view): %.1f%% reached the sky, %.1f%% a surface the cache knows, "
                        "%.1f%% one it does not, %.1f%% a face's hidden side; of the cells "
                        "in view %.1f%% count as inside a wall or under the ground\n",
                        FogAirCells[0], FogAirCells[1], FogAirCells[2], FogAirCellSize,
                        FogAirRays, rays / double(fog_air_frames), share(5), share(1), share(2),
                        share(3), share(4),
                        100.0 * double(fog_air_sums[6]) / double(std::max<u64>(fog_air_sums[5], 1)));
        }
        fog_air_sums = {};
        fog_air_frames = 0;
        if (flow > 0.0f && fog_flow_frames != 0) {
            const double frames = double(fog_flow_frames);
            const float stirred = std::exchange(fog_flow_stirred, 0.0f);
            if (BbPtLog::Detailed() && fog_flow_samples != 0) {
                const double samples = double(fog_flow_samples);
                std::printf("RT fog: flow x%.2f, parting %.2f (filling back in over %.1f s), the "
                            "wind %s walls (the air in %u x %u "
                            "x %u cells of "
                            "%.2f m round the "
                            "camera): a frame %.0f cells in moving bodies, about %.0f at the "
                            "world's surfaces; the fastest air %.2f m/s, the fog carried up to "
                            "%.2f m, the ground mist pushed aside by bodies up to %.2f m\n",
                            flow, RtTuning::FogFlowPart, flow_refill,
                            RtTuning::FogWallsStopWind ? "stopped by" : "through",
                            flow_cells[0], flow_cells[1], flow_cells[2],
                            FogFlowCellSize,
                            double(fog_flow_moving) / samples,
                            double(fog_flow_still) * FogFlowSolidEvery / samples, fog_flow_fastest,
                            fog_flow_furthest, stirred);
            }
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: gusts x%.2f: eddies of %.0f m at %.2f m/s and of %.1f m at "
                            "%.2f m/s (+%.2f in stirred air)\n",
                            gusts, 9.0, flow_phase[0], 2.5, flow_phase[1], flow_phase[2]);
            }
            if (BbPtLog::Detailed() && shots > 0.0f) {
                std::printf("RT fog: shots x%.2f: %u flashes punched the fog (%u of them a "
                            "hit paired with its muzzle flash: a channel), sent to the flow "
                            "on %u frames (first at %.0f ms old on average); left out: %u "
                            "with more than %u new lights at once, %u at a spot a light "
                            "stayed lit at; %u steady lights punched it all the same (lit "
                            "%llu records after); %u bullets' streaks followed (%u with no "
                            "muzzle flash near, left alone); a fast gun's shots from its "
                            "sparks: %u (%u hits; %u with no way known); %u flying lights "
                            "followed\n",
                            shots, fog_punch_flashes, fog_punch_paired, fog_punch_sent_frames,
                            fog_punch_first_sent
                                ? 1000.0 * fog_punch_first_age / fog_punch_first_sent
                                : 0.0,
                            fog_punch_crowded, FlashCrowd, fog_punch_steady, fog_punch_wrong,
                            (unsigned long long)FlashLongest, fog_punch_streaks,
                            fog_punch_streaks_alone, fog_gun_shots, fog_gun_hits,
                            fog_gun_unaimed, fog_projectiles);
            }
            const RtSpriteBursts::Counts burst_counts = sprite_bursts.TakeCounts();
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: bursts x%.2f: %u punches from the marked textures' bursts, "
                            "%u more joined a young punch; %u waves in bursts still drawn; "
                            "bursts that came and went: %u (%u of marked textures); left out: %u "
                            "at a steady source's place; %u punched it and then stayed (a steady "
                            "source); a frame %.0f sprite draws read, %.1f laid out otherwise\n",
                            bursts, fog_punch_bursts, fog_punch_joined, burst_counts.waves,
                            burst_counts.ended, burst_counts.ended_marked,
                            burst_counts.at_steady, burst_counts.stayed,
                            double(sprite_draws_read) / frames, double(sprite_draws_unread) / frames);
            }
        }
        fog_punch_bursts = fog_punch_joined = 0;
        sprite_draws_read = sprite_draws_unread = 0;
        fog_punch_flashes = fog_punch_paired = fog_punch_crowded = fog_punch_steady =
            fog_punch_wrong = fog_punch_streaks = fog_punch_streaks_alone = 0;
        fog_gun_shots = fog_gun_hits = fog_gun_unaimed = fog_projectiles = 0;
        fog_punch_sent_frames = fog_punch_first_sent = 0;
        fog_punch_first_age = 0.0f;
        fog_flow_frames = fog_flow_samples = 0;
        fog_flow_moving = fog_flow_still = 0;
        fog_flow_fastest = fog_flow_furthest = 0.0f;
        if (BbPtLog::Detailed() && self_shadow > 0.0f) {
            std::printf("RT fog: shadows itself x%.2f (its density in %u x %u x %u cells of "
                        "%.2f m round the camera)\n",
                        self_shadow, FogShadeCells[0], FogShadeCells[1], FogShadeCells[2],
                        FogShadeCellSize);
        }
        if (BbPtLog::Detailed() && haze.density > 0.0f) {
            const std::string floor =
                haze.floor_set ? fmt::format("its floor at {:.1f} m, {:.1f} m under the camera",
                                             haze.floor, late.eye[1] - haze.floor)
                               : std::string("its floor at the camera's height");
            std::printf("RT fog: far haze %.4f/m from %.0f m, %s, thinning over %.0f m up%s, at "
                        "most %.2f (x%.2f over the sky); sky x%.2f, sun x%.2f, long distance "
                        "lights x%.2f (%d lit)\n",
                        haze.density, haze.start, floor.c_str(), haze.height,
                        haze.height > 0.0f ? "" : " (no limit)", haze.cover, haze.over_sky,
                        haze.sky, haze.sun, haze.lights, std::popcount(recorded_distant_slots));
        }
        if (fog_shape_frames > 0) {
            const double n = double(fog_shape_frames);
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: in the sprites' shape (fill x%.2f, mist height %.1f m%s): a "
                            "frame %.0f cells read, %.0f with fog (%.0f full), %.0f held unseen; "
                            "the densest cell's sprite opacity %.3f/m (x fill = %.2f)\n",
                            fog.shape_fill, fog.mist_height, fog.mist_height > 0.0f ? "" : ": no limit",
                            double(fog_shape_read) / n, double(fog_shape_present) / n,
                            double(fog_shape_full) / n, double(fog_shape_held) / n, fog_shape_peak,
                            fog_shape_peak * fog.shape_fill);
            }
            fog_shape_frames = fog_shape_read = fog_shape_present = fog_shape_held =
                fog_shape_full = 0;
            fog_shape_peak = 0.0f;
        }
        if (levels) {
            const RtMistLevels::Counts counts = mist_levels.Stats(fog.area);
            // Its evaporation (rt_bounce.comp MistMain): 2 x MistFlowSpread (12 m^2/s) times
            // the depth over the reach squared.
            const float reach = std::max(fog.level_reach, 2.0f);
            const float evaporate =
                24.0f * std::clamp(fog.level_height, 0.05f, 8.0f) / (reach * reach);
            // ... and the wind's drag (MistMain: MistWindShare, half the fog's drift wind).
            const float blown = 0.5f * std::clamp(fog.level_wind, 0.0f, 2.0f) *
                                std::hypot(fog_drift_wind[0], fog_drift_wind[1]);
            if (BbPtLog::Detailed()) {
                std::printf("RT fog: the ground mist %.4f/m, %.2f m deep where it is fed and no "
                            "deeper anywhere (up to x%.2f denser where it gathers), lasting "
                            "about %.0f m of flat ground (evaporating %.1f cm/s), blown at %.2f "
                            "m/s (x%.2f), level %+.2f m: "
                            "area %u, %.1f hint sprites a frame, %u tiles learned (%u levels), "
                            "levels %.1f to %.1f m\n",
                            fog.level_density, fog.level_height,
                            std::clamp(fog.level_dense, 1.0f, 4.0f), fog.level_reach,
                            100.0f * evaporate, blown, fog.level_wind, fog.level_offset,
                            fog.area, double(mist_hint_sprites) / double(FogLogFrames), counts.tiles,
                            counts.levels, counts.lowest, counts.highest);
            }
            mist_hint_sprites = 0;
            // The hint sprites a frame the game keeps in each 4 m tile around the camera (the
            // camera's tile in the middle; '.': no tile learned). A tile feeds the mist by them
            // (RtMistLevels::Watch); 2 a frame or more give the full depth.
            if (BbPtLog::Detailed()) {
                const std::array<u32, 6> bins = mist_levels.SpritesAFrame(fog.area);
                std::printf("RT fog: hint sprites a frame in a learned tile: %u tiles under "
                            "0.1, %u to 0.25, %u to 0.5, %u to 1, %u to 2, %u more (2: the "
                            "mist's full depth; followed x%.2f); round the camera at "
                            "(%.0f, %.0f) looking (%+.2f, %+.2f), x across, z down:\n",
                            bins[0], bins[1], bins[2], bins[3], bins[4], bins[5],
                            fog.level_count, late.eye[0],
                            late.eye[2], late.look[0], late.look[1]);
                const RtMistLevels::AroundTiles around =
                    mist_levels.Around(fog.area, late.eye[0], late.eye[2]);
                for (int z = 0; z < RtMistLevels::AroundSide; ++z) {
                    std::printf("RT fog:  ");
                    for (int x = 0; x < RtMistLevels::AroundSide; ++x) {
                        const float n = around[size_t(z) * RtMistLevels::AroundSide + x];
                        if (n < 0.0f) {
                            std::printf("     .");
                        } else {
                            std::printf(" %5.2f", n);
                        }
                    }
                    std::printf("\n");
                }
            }
            // Its columns per frame. The counts keep running and are read as the change; a
            // change larger than the frames could count is a lost read and is not shown.
            auto* st = diagnostics;
            std::array<double, 3> columns{};
            const double frames = std::max(1.0, double(fog_mist_frames));
            bool counted = fog_mist_frames > 0;
            for (size_t i = 0; i < columns.size(); ++i) {
                const u32 word = StatsMistColumns + u32(i);
                const u32 change = st[word] - std::exchange(fog_mist_columns_read[i], st[word]);
                counted = counted && double(change) <= frames * FogMistCells * FogMistCells;
                columns[i] = double(change) / frames;
            }
            const float deepest = std::bit_cast<float>(std::exchange(st[StatsMistDeepest], 0u));
            const float mist_depth = std::clamp(fog.level_height, 0.05f, 8.0f);
            // (columns with mist whose wisps stand still because walls hold off the wind)
            const double held_columns =
                double(st[StatsMistHeld] -
                       std::exchange(fog_mist_held_read, st[StatsMistHeld])) /
                frames;
            if (!fog_mist_held) {
                std::printf("RT fog: the ground mist is OFF (no buffer or no shape pipeline)\n");
            } else if (counted) {
                const float flow_highest = std::exchange(fog_flow_highest, 0.0f);
                if (BbPtLog::Detailed()) {
                    std::printf("RT fog: the ground mist: of %d x %d columns of a metre round the "
                                "camera %.0f have ground, %.0f are fed by hint sprites over them "
                                "and %.0f hold mist (walls hold the wind off %.0f of those: their "
                                "wisps stand), the most in one %.2f m's worth (it stands "
                                "%.2f m high there, x%.2f as dense); the flow has carried fog "
                                "up %.2f m at most\n",
                                FogMistCells, FogMistCells, columns[0], columns[1], columns[2],
                                held_columns, deepest, std::min(deepest, mist_depth),
                                std::max(deepest / mist_depth, 1.0f),
                                flow_highest);
                }
            }
            fog_mist_frames = 0;
        }
    }
}

bool RtBounce::ReserveGlare(u32 width, u32 height) {
    if (!glare_levels.empty() && glare_width == width && glare_height == height) {
        return true;
    }
    if (!glare_levels.empty()) {
        // A frame in flight may still use the previous ones.
        scheduler.DeferOperation(
            [levels = std::make_shared<std::vector<GlareLevel>>(std::move(glare_levels))] {
                levels->clear();
            });
        glare_levels.clear();
    }
    glare_width = glare_height = 0;
    constexpr auto format = vk::Format::eR16G16B16A16Sfloat;
    u32 w = (width + 3) / 4, h = (height + 3) / 4;
    for (u32 i = 0; i < GlareLevels && (i == 0 || std::min(w, h) >= 4); ++i) {
        GlareLevel level{.image = VideoCore::UniqueImage(instance.GetDevice(),
                                                         instance.GetAllocator()),
                         .width = w,
                         .height = h};
        if (!level.image.TryCreate(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = format,
                .extent = {w, h, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                .initialLayout = vk::ImageLayout::eUndefined,
            })) {
            std::printf("RT GI: no exposure or glare (no memory for a %ux%u level)\n", w, h);
            glare_levels.clear();
            return false;
        }
        level.view = Check(instance.GetDevice().createImageViewUnique({
            .image = vk::Image(level.image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        glare_levels.push_back(std::move(level));
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    glare_width = width;
    glare_height = height;
    glare_fresh = true;
    std::printf("RT GI: glare: %zu levels from %ux%u under a %ux%u picture\n",
                glare_levels.size(), glare_levels[0].width, glare_levels[0].height, width,
                height);
    return true;
}

bool RtBounce::ApplyExposure(VideoCore::ImageId picture_id, float glare,
                             const BbSettings::PostGrade& grade) {
    ++eye_applies;
    if (problem || !picture_id || !apply_pipeline) {
        return false;
    }
    // Exposure applies only while the picture is measured (a loading screen is not).
    const bool measured = eye_unmeasured < EyeUnmeasuredFrames;
    const bool fresh = eye_unmeasured == 0;
    if (measured) {
        ++eye_unmeasured;
    }
    const auto& settings = BbSettings::Get();
    const bool automatic = measured && settings.rt_gi_eye.load() && exposure_histogram;
    if (!automatic) {
        automatic_exposure_active = false;
    }
    const bool meter = automatic && fresh;
    const bool expose = meter || (automatic && automatic_exposure_active);
    if (!expose && glare <= 0.0f && !grade.Active()) {
        return false;
    }
    const auto picture_at = scene_images.Describe(picture_id);
    auto& picture = *picture_at.image;
    if (picture.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        !(picture.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        if (!eye_warned) {
            eye_warned = true;
            std::printf("RT GI: no exposure or glare (picture %s %ux%u storage %d)\n",
                        vk::to_string(picture.info.pixel_format).c_str(),
                        picture.info.size.width, picture.info.size.height,
                        int(bool(picture.usage_flags & vk::ImageUsageFlagBits::eStorage)));
        }
        return false;
    }
    // A grade alone runs only the final pass. Its unused image bindings still need valid views.
    if (grade.Active() && !meter && glare <= 0.0f) {
        if (glare_levels.empty() && !ReserveGlare(1, 1)) return false;
    } else if (!ReserveGlare(picture_at.width, picture_at.height)) {
        return false;
    }
    const u32 tiles_x = (picture_at.width + ExposureLocalTile - 1) / ExposureLocalTile;
    const u32 tiles_y = (picture_at.height + ExposureLocalTile - 1) / ExposureLocalTile;
    const u64 grid_bytes = u64(tiles_x) * tiles_y * ExposureLocalBins * 2 * sizeof(float);
    // A fresh capture is required because the previous depth may no longer match the picture.
    // Allow two output pixels of rounding when the picture is reconstructed at a different size.
    const bool local_requested =
        meter && settings.rt_eye_local.load() &&
        scene_captured_this_frame && scene_valid && scene_full && scene_frame == recorded_frame &&
        frames_without_record == 0 && scene_width == recorded_width &&
        scene_height == recorded_height && scene_width && scene_height &&
        picture_at.width && picture_at.height &&
        std::abs(double(picture_at.width) -
                 double(picture_at.height) * scene_width / scene_height) <= 2.0;
    if (local_requested && grid_bytes > local_exposure_grid_bytes &&
        (local_exposure_failed_bytes == 0 || grid_bytes < local_exposure_failed_bytes)) {
        auto grid = RtBuffer::Create(instance, grid_bytes, {}, RtBuffer::Memory::Device);
        if (grid) {
            if (local_exposure_grid) {
                scheduler.DeferOperation(
                    [old = std::shared_ptr<RtBuffer>(std::move(local_exposure_grid))] {});
            }
            local_exposure_grid = std::move(grid);
            local_exposure_grid_bytes = grid_bytes;
        } else {
            // Try a smaller request later, but avoid repeating a failed size each frame.
            local_exposure_failed_bytes = grid_bytes;
        }
    }
    const bool local = local_requested && grid_bytes <= local_exposure_grid_bytes;
    if (local && !local_exposure_reported) {
        local_exposure_reported = true;
        std::printf("RT exposure: depth-aware local exposure %ux%u -> %ux%u\n",
                    scene_width, scene_height, picture_at.width, picture_at.height);
    }
    const RtProfileScope profile{"RT GI exposure"};
    scheduler.EndRendering();
    const RtSceneImage picture_bound = scene_images.Bind(
        picture_id, vk::Format::eR16G16B16A16Sfloat, vk::ImageAspectFlagBits::eColor,
        vk::ImageUsageFlags{vk::ImageUsageFlagBits::eStorage},
        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    const vk::ImageView picture_view = picture_bound.view;
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    if (glare_fresh) {
        glare_fresh = false;
        std::vector<vk::ImageMemoryBarrier2> made;
        for (const GlareLevel& level : glare_levels) {
            made.push_back({
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask =
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = vk::Image(level.image),
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            });
        }
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = u32(made.size()), .pImageMemoryBarriers = made.data()});
    }
    const vk::DescriptorBufferInfo eye_info{eye->buffer, 0, VK_WHOLE_SIZE};
    static_assert(sizeof(FrameData) >= ExposureHistogramBytes);
    // Glare still needs a valid descriptor if histogram allocation failed.
    const vk::DescriptorBufferInfo histogram_info{
        exposure_histogram ? exposure_histogram->buffer : frame_buffer->buffer,
        0, ExposureHistogramBytes};
    const vk::DescriptorBufferInfo scene_full_info{
        local ? scene_full->buffer : frame_buffer->buffer, 0,
        local ? u64(scene_width) * scene_height * 2 * sizeof(u32) : sizeof(FrameData)};
    const vk::DescriptorBufferInfo local_grid_info{
        local ? local_exposure_grid->buffer : frame_buffer->buffer, 0,
        local ? grid_bytes : sizeof(FrameData)};
    const bool local_probe = local && local_exposure_readback && !local_exposure_probe_pending &&
                             local_exposure_probe_uv[0] >= 0.0f &&
                             local_exposure_probe_uv[1] >= 0.0f;
    const auto output_pixel = [](float uv, u32 size) {
        return std::min(u32(std::clamp(uv, 0.0f, 1.0f) * float(size)), size - 1);
    };
    if (local_probe) {
        local_exposure_probe_pixel = {
            output_pixel(local_exposure_probe_uv[0], picture_at.width),
            output_pixel(local_exposure_probe_uv[1], picture_at.height),
        };
    }
    const float local_strength = std::clamp(settings.rt_eye_local_strength.load(), 0.0f, 2.5f);
    const vk::DescriptorBufferInfo local_probe_info{
        local_probe ? local_exposure_readback->buffer : frame_buffer->buffer, 0, EyeStateBytes};
    const vk::DescriptorImageInfo picture_info{.imageView = picture_view,
                                               .imageLayout = vk::ImageLayout::eGeneral};
    const vk::MemoryBarrier2 between{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *apply_pipeline);
    const u32 levels = u32(glare_levels.size());
    const auto now = std::chrono::steady_clock::now();
    const float elapsed = std::chrono::duration<float>(now - automatic_exposure_time).count();
    const float seconds = std::min(elapsed, 0.1f);
    const auto share = [seconds](float time) {
        return 1.0f - std::exp(-seconds * EyeTimeConstants / time);
    };
    float automatic_limit = std::clamp(settings.rt_gi_eye_max.load(), 1.0f, 16.0f);
    ExposurePush exposure{
        0, glare, float(levels), expose ? 1.0f : 0.0f,
        {int(meter), int(!automatic_exposure_active || elapsed > 0.5f), 0, int(local)},
        {EyeKey, std::clamp(settings.rt_gi_eye_min.load(), 0.25f, 1.0f),
         automatic_limit,
         std::clamp(settings.rt_eye_bias.load(), -3.0f, 3.0f)},
        {share(1.5f), share(0.6f), std::clamp(settings.rt_eye_recovery.load(), 0.0f, 1.0f),
         std::clamp(settings.rt_eye_knee.load(), 0.0f, 1.0f)},
        local ? std::array{float(scene_width), float(scene_height), scene_jitter[0],
                           scene_jitter[1]}
              : std::array<float, 4>{},
        {local_strength, local && settings.rt_debug_local_exposure_map.load() ? 1.0f : 0.0f,
         local_probe ? float(local_exposure_probe_pixel[0]) : -1.0f,
         local_probe ? float(local_exposure_probe_pixel[1]) : -1.0f}};
    exposure.grade = grade.grade;
    exposure.tint = grade.tint;
    exposure.control[2] = grade.flags;
    if (meter) {
        // The preceding automatic dispatch can still be reading and updating the same bins.
        const vk::MemoryBarrier2 before_clear{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before_clear});
        cmdbuf.fillBuffer(exposure_histogram->buffer, 0, ExposureHistogramBytes, 0);
        const vk::MemoryBarrier2 cleared{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &cleared});
        automatic_exposure_active = true;
        automatic_exposure_time = now;
    }
    // One pass: `read` and `written` are levels (every binding holds an image, used or not).
    const auto pass = [&](s32 mode, u32 read, u32 written, u32 width, u32 height) {
        const vk::DescriptorImageInfo read_info{.sampler = *glare_sampler,
                                                .imageView = *glare_levels[read].view,
                                                .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo written_info{.imageView = *glare_levels[written].view,
                                                   .imageLayout = vk::ImageLayout::eGeneral};
        const std::array writes = {
            vk::WriteDescriptorSet{.dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                   .pImageInfo = &read_info},
            vk::WriteDescriptorSet{.dstBinding = 1,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageImage,
                                   .pImageInfo = &written_info},
            vk::WriteDescriptorSet{.dstBinding = 12,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &eye_info},
            vk::WriteDescriptorSet{.dstBinding = 13,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageImage,
                                   .pImageInfo = &picture_info},
            vk::WriteDescriptorSet{.dstBinding = 14,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &histogram_info},
            vk::WriteDescriptorSet{.dstBinding = 15,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &scene_full_info},
            vk::WriteDescriptorSet{.dstBinding = 16,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &local_grid_info},
            vk::WriteDescriptorSet{.dstBinding = 17,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &local_probe_info},
        };
        ExposurePush push = exposure;
        push.mode = mode;
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *apply_pipeline_layout, 0,
                                    writes);
        cmdbuf.pushConstants(*apply_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
    };
    const u32 other = levels > 1 ? 1 : 0;
    if (meter || glare > 0.0f) {
        pass(0, other, 0, glare_levels[0].width, glare_levels[0].height);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &between});
    }
    if (meter) {
        pass(4, other, 0, 8, 8);
        const vk::MemoryBarrier2 meter_written{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite |
                             vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &meter_written});
    }
    if (local) {
        pass(5, other, 0, tiles_x * 8, tiles_y * 8);
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &between});
    }
    if (glare > 0.0f) {
        for (u32 i = 1; i < levels; ++i) {
            pass(1, i - 1, i, glare_levels[i].width, glare_levels[i].height);
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &between});
        }
        for (u32 i = levels - 1; i > 0; --i) {
            pass(2, i, i - 1, glare_levels[i - 1].width, glare_levels[i - 1].height);
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &between});
        }
    }
    pass(3, 0, other, picture_at.width, picture_at.height);
    if (local_probe) {
        // Read the probed pixel only after the submission that wrote it has finished.
        const vk::MemoryBarrier2 probe_written{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &probe_written});
        local_exposure_probe_strength = local_strength;
        local_exposure_probe_tick = scheduler.CurrentTick();
        local_exposure_probe_pending = true;
    }
    // The game's post chain samples it next (Transit on its bind waits for compute writes).
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    scene_images.Release(picture_bound);
    return true;
}

void RtBounce::WriteWindowLights(FrameData& frame, const Options& options) {
    // Padding on each side of a window's box (m): a flat pane's box has no depth to meet.
    constexpr float Pad = 0.05f;
    const std::array<float, 3> camera{frame.inv_view[3], frame.inv_view[7], frame.inv_view[11]};
    // One beam per side of a window, the heading turned in equal steps, and one per placed
    // beam.
    struct Beam {
        std::array<float, 16> rows; ///< its slot, as FrameData::window_lights holds it
        std::array<float, 4> plane; ///< aperture plane of a tilted placed beam
        float away;                 ///< m from the camera to the air it lights
    };
    std::vector<Beam> beams;
    // A beam lights its box (`min` to `max`) swept along its direction up to its reach and
    // widened by its spread (the tangent of its half angle). Its distance is the camera's
    // distance to the box where the beam comes nearest, so a window far overhead whose beam
    // lands at the camera is near.
    const auto away = [&](const std::array<float, 3>& min, const std::array<float, 3>& max,
                          const std::array<float, 3>& direction, float reach, float spread) {
        float along = 0.0f;
        for (size_t c = 0; c < 3; ++c) {
            along += (camera[c] - 0.5f * (min[c] + max[c])) * direction[c];
        }
        along = std::clamp(along, 0.0f, reach);
        float d2 = 0.0f;
        for (size_t c = 0; c < 3; ++c) {
            const float p = camera[c] - along * direction[c];
            const float d = std::max({min[c] - p, p - max[c], 0.0f});
            d2 += d * d;
        }
        return std::max(std::sqrt(d2) - along * spread, 0.0f);
    };
    for (const auto& light : options.window_lights) {
        auto shine = light.shine;
        const float spread = std::tan(shine.spread * 3.14159265f / 180.0f);
        const float level = CandleBrightness * shine.intensity;
        for (int side = 0; side < shine.sides; ++side) {
            const auto direction = shine.Direction();
            Beam beam{};
            for (size_t c = 0; c < 3; ++c) {
                beam.rows[c] = 0.5f * (light.min[c] + light.max[c]);
                beam.rows[4 + c] = 0.5f * (light.max[c] - light.min[c]) + Pad;
                beam.rows[8 + c] = direction[c];
                beam.rows[12 + c] = level * shine.colour[c];
            }
            beam.rows[3] = float(light.entry);
            beam.rows[7] = shine.reach;
            beam.rows[11] = spread;
            // Mesh beams have no rectangle height, so this slot can carry their side override.
            beam.rows[15] = shine.force_direction ? 1.0f : 0.0f;
            beam.away = away(light.min, light.max, direction, shine.reach, spread);
            beams.push_back(beam);
            shine.heading += 360.0f / float(shine.sides);
        }
    }
    // A placed beam (docs/RT_SHADOWS.md, "Placed beams"): its rectangle is the glass. The
    // entry is -1, the half-width axis stands for the box and the half height follows the
    // colour (rt_bounce.comp PlacedBeam).
    size_t placed = 0;
    for (const auto& l : options.point_lights) {
        if (!l.beam) {
            continue;
        }
        ++placed;
        const float reach = std::max(l.reach, 0.1f);
        const float spread = std::tan(l.spread * 3.14159265f / 180.0f);
        float half_diagonal = 0.0f;
        const auto shape = PanelShape(l, reach, half_diagonal);
        const auto direction = PlacedBeamDirection(shape, l.beam_tilt);
        Beam beam{};
        std::array<float, 3> min, max;
        for (size_t c = 0; c < 3; ++c) {
            const float half = std::abs(shape[4 + c]) + std::abs(shape[8 + c]);
            min[c] = l.position[c] - half;
            max[c] = l.position[c] + half;
            beam.rows[c] = l.position[c];
            beam.rows[4 + c] = shape[4 + c];
            beam.rows[8 + c] = direction[c];
            beam.rows[12 + c] = CandleBrightness * l.colour[c];
        }
        if (direction != std::array<float, 3>{shape[0], shape[1], shape[2]}) {
            const float cosine =
                shape[0] * direction[0] + shape[1] * direction[1] + shape[2] * direction[2];
            beam.plane = {shape[0], shape[1], shape[2], cosine};
        }
        beam.rows[3] = -1.0f;
        beam.rows[7] = reach;
        beam.rows[11] = spread;
        beam.rows[15] = std::sqrt(shape[8] * shape[8] + shape[9] * shape[9] +
                                  shape[10] * shape[10]);
        beam.away = away(min, max, direction, reach, spread);
        beams.push_back(beam);
    }
    std::ranges::stable_sort(beams, {}, &Beam::away);
    const u32 count = u32(std::min<size_t>(beams.size(), MaxWindowLights));
    for (u32 i = 0; i < count; ++i) {
        std::memcpy(frame.window_lights.data() + 16 * i, beams[i].rows.data(),
                    16 * sizeof(float));
        std::ranges::copy(beams[i].plane, frame.beam_planes.data() + 4 * i);
    }
    if (const u32 told = u32(placed) << 20 ^ u32(beams.size()) << 8 ^ count;
        told != window_lights_told) {
        window_lights_told = told;
        std::printf("RT window lights: %zu windows shine in the scene with %zu beams, and %zu "
                    "placed beams; %u of them all light it\n",
                    options.window_lights.size(), beams.size() - placed, placed, count);
    }
}

// The light list when it changes (at most every 600 records), and the hooked draws behind it.
void RtBounce::ReportLights(const FrameData& frame, u32 count) {
    ++records;
    // The visible lamps change with every turn of the camera, so later reports are a summary;
    // only the first one lists every lamp.
    const bool changed = count != reported_count || lights.size() != reported.size();
    if (!changed || records < next_report) {
        return;
    }
    next_report = records + 600;
    const bool full = reported_count == ~0u;
    reported_count = count;
    reported = lights;
    // Record the light list cadence even when the routine listing is quiet.
    if (!BbPtLog::Detailed()) {
        return;
    }
    std::printf("RT bounce: %u lamps known in this area, %u on screen (%zu distinct records from "
                "%u light draws%s)\n",
                count, visible_lamps, lights.size(), light_draws,
                dropped ? ", some over the limit" : "");
    for (u32 i = 0; full && i < count; ++i) {
        const float* l = frame.lights.data() + 12 * i;
        std::printf("RT bounce:   lamp %u at (%.2f %.2f %.2f) radius %.2f m colour (%.3f %.3f "
                    "%.3f) specular (%.3f %.3f %.3f) exponent scale %.2f\n",
                    i, l[0], l[1], l[2], l[3] > 0.0f ? 1.0f / std::sqrt(l[3]) : 0.0f, l[4],
                    l[5], l[6], l[8], l[9], l[10], l[11]);
    }
}

} // namespace Vulkan
