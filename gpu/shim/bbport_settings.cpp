// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_settings.h"
#include "bbport_pt_log.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace BbSettings {

namespace {

struct PtFoliageValues {
    bool rt_foliage{};
    bool rt_leaf_light{};
    bool rt_foliage_solid{};
};

constexpr PtFoliageValues FoliageOff{};
constexpr PtFoliageValues FoliageSolid{.rt_foliage = true, .rt_foliage_solid = true};
constexpr PtFoliageValues FoliageLit{.rt_foliage = true, .rt_leaf_light = true};

struct PtQualityValues {
    int rt_bounce_count;
    int rt_reflect_rays;
    int rt_reflect_bounces;
    bool rt_half_bounce;
    bool rt_close_bounces;
    int rt_lamp_rays;
    bool rt_fog;
    bool rt_reactive_mist;
    bool rt_fog_physics;
    bool rt_extra_indirect;
    bool rt_extra_rough;
    int rt_fog_quality;
    PtFoliageValues foliage;
};

// Low, Med, High and Ultra. Lamp mode 1 samples one lamp, mode 0 traces every lamp.
constexpr PtQualityValues PtProfiles[] = {
    {1, 1, 1, true, false, 1, false, false, false, false, false, 2, FoliageOff},
    {2, 2, 2, true, true, 1, true, false, false, false, false, 2, FoliageSolid},
    {4, 4, 2, true, true, 1, true, true, true, true, false, 4, FoliageLit},
    {4, 8, 4, false, true, 0, true, true, true, true, true, 4, FoliageLit},
};
constexpr std::string_view PtQualityNames[] = {"low", "med", "high", "ultra", "custom"};
static_assert(std::size(PtProfiles) == static_cast<size_t>(PtQuality::Custom));
static_assert(std::size(PtQualityNames) == std::size(PtProfiles) + 1);

const char* RequestedDenoiserName(int choice) {
#ifdef BB_NRD
    if (choice == 2) return "NRD-SH";
#endif
    return choice == 1 ? "RR" : "Built-in";
}

// The quality INI values hold the player's Custom settings while a named profile runs.
// The game menu and the overlay can save on different threads.
std::mutex pt_mutex;
std::optional<PtQualityValues> custom_pt;
std::optional<LightSampling> saved_light_sampling;

PtQualityValues ReadPtQuality(const Values& v) {
    return {v.rt_bounce_count, v.rt_reflect_rays, v.rt_reflect_bounces,
            v.rt_half_bounce, v.rt_close_bounces, v.rt_lamp_rays,
            v.rt_fog, v.rt_reactive_mist, v.rt_fog_physics,
            v.rt_extra_indirect, v.rt_extra_rough, v.rt_fog_quality,
            {v.rt_foliage, v.rt_leaf_light, v.rt_foliage_solid}};
}

void ApplyPtQuality(Values& v, const PtQualityValues& quality) {
    v.rt_bounce_count = quality.rt_bounce_count;
    v.rt_reflect_rays = quality.rt_reflect_rays;
    v.rt_reflect_bounces = quality.rt_reflect_bounces;
    v.rt_half_bounce = quality.rt_half_bounce;
    v.rt_close_bounces = quality.rt_close_bounces;
    v.rt_lamp_rays = quality.rt_lamp_rays;
    v.rt_fog = quality.rt_fog;
    v.rt_reactive_mist = quality.rt_reactive_mist;
    v.rt_fog_physics = quality.rt_fog_physics;
    v.rt_extra_indirect = quality.rt_extra_indirect;
    v.rt_extra_rough = quality.rt_extra_rough;
    v.rt_fog_quality = quality.rt_fog_quality;
    v.rt_foliage = quality.foliage.rt_foliage;
    v.rt_leaf_light = quality.foliage.rt_leaf_light;
    v.rt_foliage_solid = quality.foliage.rt_foliage_solid;
}

PtQuality ParsePtQuality(std::string_view name) {
    for (size_t i = 0; i < std::size(PtQualityNames); ++i) {
        if (PtQualityNames[i] == name) return static_cast<PtQuality>(i);
    }
    return PtQuality::Custom;
}

const char* Path() {
    const char* env = std::getenv("BB_CONFIG");
    return env && env[0] ? env : "bbport.ini";
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

// Read global fog preferences before checking for legacy quality settings.
bool ReadFogPreferences(Values& v, std::string_view key, const std::string& value) {
    if (key == "rt_fog_physics_area") {
        char* end = nullptr;
        // strtoll saturates on overflow, so even extreme values clamp before narrowing.
        const long long number = std::strtoll(value.c_str(), &end, 10);
        if (end != value.c_str() && *end == '\0') {
            v.rt_fog_physics_area = int(std::clamp<long long>(number, FogPhysicsMin, FogPhysicsMax));
        }
        return true;
    }
    if (key == "rt_fog_slow_offscreen") {
        v.rt_fog_slow_offscreen = std::strtoll(value.c_str(), nullptr, 10) != 0;
    } else if (key == "rt_fog_pair_near_layers") {
        v.rt_fog_pair_near_layers = std::strtoll(value.c_str(), nullptr, 10) != 0;
    } else if (key == "rt_fog_parallel_filter") {
        v.rt_fog_parallel_filter = std::strtoll(value.c_str(), nullptr, 10) != 0;
    } else if (key == "rt_fog_rest") {
        v.rt_fog_rest = std::strtoll(value.c_str(), nullptr, 10) != 0;
    } else {
        return false;
    }
    return true;
}

/// The FPS overlay's readouts: key=0|1 each, in the order the menu lists them.
struct Readout {
    const char* key;
    std::atomic<bool> Values::*member;
};
constexpr Readout Readouts[] = {
    {"show_fps", &Values::show_fps},
    {"show_frame_times", &Values::show_frame_times},
    {"show_latency", &Values::show_latency},
    {"show_vram", &Values::show_vram},
    {"show_gpu", &Values::show_gpu},
    {"show_cpu", &Values::show_cpu},
    {"show_ram", &Values::show_ram},
    {"show_fps_graph", &Values::show_fps_graph},
    {"counter_colors", &Values::counter_colors},
};

// Keep the keys independent of menu labels and the quality preset migration for legacy rt_ keys.
constexpr const char* PostStyles[] = {"original", "realism", "gothic", "cinematic", "moonlit"};
constexpr const char* PostTones[] = {"preset", "unchanged", "neutral", "filmic", "high_contrast"};
static_assert(std::size(PostStyles) == std::size(PostStyleNames));
static_assert(std::size(PostTones) == std::size(PostToneNames));

template <size_t N>
int PostIndex(const char* const (&names)[N], std::string_view value) {
    for (size_t i = 1; i < N; ++i) {
        if (value == names[i]) return int(i);
    }
    return 0;
}

void ReadPost(PostSettings& post, std::string_view key, std::string_view value) {
    constexpr std::string_view prefix = "post_strength_";
    if (key == "post_style") {
        post.style = PostIndex(PostStyles, value);
    } else if (key == "post_tone") {
        post.tone = PostIndex(PostTones, value);
    } else if (key == "post_sharpness" || key.starts_with(prefix)) {
        const bool sharpen = key == "post_sharpness";
        const int index = sharpen ? 0 : PostIndex(PostStyles, key.substr(prefix.size()));
        int percent = 0;
        const auto end = value.data() + value.size();
        const auto [pos, error] = std::from_chars(value.data(), end, percent);
        if ((sharpen || index) && error == std::errc{} && pos == end) {
            auto& target = sharpen ? post.sharpness : post.strength[index];
            target = std::clamp(percent, 0, 100);
        }
    }
}

void Set(Values& v, const std::string& key, const std::string& value) {
    if (ReadFogPreferences(v, key, value)) return;
    if (key.starts_with("post_")) {
        ReadPost(v.post, key, value);
        return;
    }
    const float f = float(std::atof(value.c_str()));
    const int i = std::atoi(value.c_str());
    for (const Readout& readout : Readouts) {
        if (key == readout.key) {
            v.*readout.member = value != "0";
            return;
        }
    }
    if (key == "upscaler") {
        for (int u = 0; u < UpscalerCount; ++u) {
            if (value == UpscalerName(u)) {
                v.upscaler = u;
            }
        }
    } else if (key == "frame_gen") {
        for (int g = 0; g < FrameGenCount; ++g) {
            if (value == FrameGenName(g)) {
                v.frame_gen = g;
            }
        }
    } else if (key == "frame_gen_multiplier") {
        v.frame_gen_multiplier = std::clamp(i, 2, 4);
    } else if (key == "frame_gen_fit_display") {
        v.frame_gen_fit_display = i != 0;
    } else if (key == "preset") {
        v.preset = std::clamp(i, 0, PresetCount - 1);
    } else if (key == "sharpen") {
        v.sharpen = i != 0;
    } else if (key == "sharpness") {
        v.sharpness = Clamp(f, 0.0f, 2.0f);
    } else if (key == "jitter") {
        v.jitter = i != 0;
    } else if (key == "reactive") {
        v.reactive = i != 0;
    } else if (key == "object_motion") {
        v.object_motion = i != 0;
    } else if (key == "fsr411_backend") {
        v.fsr411_backend = value == "dx12" ? Fsr411Dx12 : Fsr411Vulkan;
    } else if (key == "fsr41_version") {
        v.fsr41_version = value == "fsr411" ? UpscalerFsr411 : UpscalerFsr412;
    } else if (key == "object_motion_cache") {
        v.object_motion_cache = value == "1";
    } else if (key == "fsr_compatibility_options") {
        v.fsr_compatibility_options = value == "1";
    } else if (key == "reactive_scale") {
        v.reactive_scale = Clamp(f, 0.0f, 16.0f);
    } else if (key == "reactive_threshold") {
        v.reactive_threshold = Clamp(f, 0.0f, 1.0f);
    } else if (key == "reactive_max") {
        v.reactive_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "debug_view") {
        v.debug_view = std::clamp(i, 0, DebugViewCount - 1);
    } else if (key == "rt_shadows") {
        v.rt_shadows = i != 0;
    } else if (key == "rt_foliage") {
        v.rt_foliage = i != 0;
    } else if (key == "rt_manual_static_foliage") {
        v.rt_manual_static_foliage = i != 0;
    } else if (key == "rt_leaf_light") {
        v.rt_leaf_light = i != 0;
    } else if (key == "rt_foliage_solid") {
        v.rt_foliage_solid = i != 0;
    } else if (key == "rt_player_light_off") {
        v.rt_player_light_off = i != 0;
    } else if (key == "rt_lamp_core_characters") {
        v.rt_lamp_core_characters = i != 0;
    } else if (key == "rt_lamp_rays") {
        v.rt_lamp_rays = std::clamp(i, 0, 1);
    } else if (key == "rt_keep_placed_lights") {
        v.rt_keep_placed_lights = i != 0;
    } else if (key == "rt_fill_lights_off") {
        v.rt_fill_lights_off = i != 0;
    } else if (key == "rt_lit_sprite_tint") {
        v.rt_lit_sprite_tint = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_light_sprites") {
        v.rt_light_sprites = i != 0;
    } else if (key == "rt_fire_flicker" || key == "rt_sprite_light_flicker") {
        v.rt_fire_flicker = key == "rt_fire_flicker" ? i != 0 : f > 0.0f;
    } else if (key == "rt_fog") {
        v.rt_fog = i != 0;
    } else if (key == "rt_reactive_mist") {
        v.rt_reactive_mist = i != 0;
    } else if (key == "rt_fog_physics") {
        v.rt_fog_physics = i != 0;
    } else if (key == "rt_fog_density") {
        v.rt_fog_density = Clamp(f, 0.0f, 0.5f);
    } else if (key == "rt_fog_height") {
        v.rt_fog_height = Clamp(f, 0.1f, 50.0f);
    } else if (key == "rt_fog_wind") {
        v.rt_fog_wind = Clamp(f, 0.0f, 10.0f);
    } else if (key == "rt_fog_forward") {
        v.rt_fog_forward = Clamp(f, -0.9f, 0.9f);
    } else if (key == "rt_fog_ambient") {
        v.rt_fog_ambient = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_sun") {
        v.rt_fog_sun = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_lamps") {
        v.rt_fog_lamps = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_distance") {
        v.rt_fog_distance = Clamp(f, 4.0f, 500.0f);
    } else if (key == "rt_fog_colour_r") {
        v.rt_fog_r = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_colour_g") {
        v.rt_fog_g = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_colour_b") {
        v.rt_fog_b = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_smoke_amount") {
        v.rt_fog_smoke_amount = Clamp(f, 0.0f, 4.0f);
    } else if (key == "rt_fog_window_beam") {
        v.rt_fog_window_beam = Clamp(f, 0.25f, 32.0f);
    } else if (key == "rt_fog_puff_density") {
        v.rt_fog_puff_density = Clamp(f, 0.0f, 5.0f);
    } else if (key == "rt_fog_shape_fill") {
        v.rt_fog_shape_fill = Clamp(f, 0.01f, 100.0f);
    } else if (key == "rt_fog_mist_height") {
        v.rt_fog_mist_height = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_keep_game_fog") {
        v.rt_keep_game_fog = i != 0;
    } else if (key == "rt_fog_game") {
        v.rt_fog_game = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_far_density") {
        v.rt_fog_far_density = Clamp(f, 0.0f, 0.5f);
    } else if (key == "rt_fog_far_start") {
        v.rt_fog_far_start = Clamp(f, 0.0f, 2000.0f);
    } else if (key == "rt_fog_far_height") {
        v.rt_fog_far_height = Clamp(f, 0.0f, 2000.0f);
    } else if (key == "rt_fog_far_max") {
        v.rt_fog_far_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_far_sky") {
        v.rt_fog_far_sky = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_far_sun") {
        v.rt_fog_far_sun = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_far_lights") {
        v.rt_fog_far_lights = Clamp(f, 0.0f, 8.0f);
    } else if (key == "rt_fog_far_colour_r") {
        v.rt_fog_far_r = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_far_colour_g") {
        v.rt_fog_far_g = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_far_colour_b") {
        v.rt_fog_far_b = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_detail") {
        v.rt_fog_detail = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_wisp_style") {
        v.rt_fog_wisp_style = std::clamp(i, 0, 2);
    } else if (key == "rt_fog_mist_detail") {
        v.rt_fog_mist_detail = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_mist_detail_size") {
        v.rt_fog_mist_detail_size = Clamp(f, 1.0f, 16.0f);
    } else if (key == "rt_fog_worley") {
        v.rt_fog_worley = i != 0;
    } else if (key == "rt_fog_stringy") {
        v.rt_fog_stringy = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_level_density") {
        v.rt_fog_level_density = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_level_reach") {
        v.rt_fog_level_reach = Clamp(f, 0.0f, 64.0f);
    } else if (key == "rt_fog_level_height") {
        v.rt_fog_level_height = Clamp(f, 0.05f, 8.0f);
    } else if (key == "rt_fog_level_offset") {
        v.rt_fog_level_offset = Clamp(f, -4.0f, 4.0f);
    } else if (key == "rt_fog_level_wind") {
        v.rt_fog_level_wind = Clamp(f, 0.0f, 2.0f);
    } else if (key == "rt_fog_level_dense") {
        v.rt_fog_level_dense = Clamp(f, 1.0f, 4.0f);
    } else if (key == "rt_fog_forward_share") {
        v.rt_fog_forward_share = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_beam_dust") {
        v.rt_fog_beam_dust = Clamp(f, 0.0f, 0.2f);
    } else if (key == "rt_fog_far_floor_on") {
        v.rt_fog_far_floor_on = i != 0;
    } else if (key == "rt_fog_far_floor") {
        v.rt_fog_far_floor = Clamp(f, -5000.0f, 5000.0f);
    } else if (key == "rt_fog_far_over_sky") {
        v.rt_fog_far_over_sky = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_fog_wind_follow") {
        v.rt_fog_wind_follow = Clamp(f, 0.0f, 20.0f);
    } else if (key == "rt_fog_view") { // env only, not saved
        v.rt_fog_view = std::clamp(i, 0, 5);
    } else if (key == "rt_bounce_count") {
        v.rt_bounce_count = std::clamp(i, 1, 4);
    } else if (key == "rt_gi_eye") {
        v.rt_gi_eye = i != 0;
    } else if (key == "rt_eye_bias") {
        v.rt_eye_bias = Clamp(f, -3.0f, 3.0f);
    } else if (key == "rt_eye_recovery") {
        v.rt_eye_recovery = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_eye_knee") {
        v.rt_eye_knee = Clamp(f, 0.0f, 1.0f);
    } else if (key == "rt_eye_local") {
        v.rt_eye_local = i != 0;
    } else if (key == "rt_eye_local_strength") {
        v.rt_eye_local_strength = Clamp(f, 0.0f, 2.5f);
    } else if (key == "rt_gi_camera_light_off") {
        v.rt_gi_camera_light_off = i != 0;
    } else if (key == "rt_reflect") {
        v.rt_reflect = i != 0;
    } else if (key == "rt_reflect_strength") {
        v.rt_reflect_strength = Clamp(f, 0.0f, 4.0f);
    } else if (key == "rt_reflect_rays") {
        v.rt_reflect_rays = std::clamp(i, 1, ReflectRaysMax);
    } else if (key == "rt_reflect_bounces") {
        v.rt_reflect_bounces = std::clamp(i, 1, 4);
    } else if (key == "rt_glass_refraction_on" || key == "rt_glass_refraction") {
        v.rt_glass_refraction_on = key == "rt_glass_refraction_on" ? i != 0 : f > 0.0f;
    } else if (key == "rt_metal_reflections" || key == "rt_reflect_metal") {
        v.rt_metal_reflections = key == "rt_metal_reflections" ? i != 0 : f > 0.0f;
    } else if (key == "rt_sharp_metal") {
        v.rt_sharp_metal = i != 0;
    } else if (key == "rt_glass_through") {
        v.rt_glass_through = i != 0;
    } else if (key == "rt_glass_see_through") {
        v.rt_glass_see_through = i != 0;
    } else if (key == "rt_glass_reflect") {
        v.rt_glass_reflect = Clamp(f, 0.0f, 4.0f);
    } else if (key == "rt_glass_grime") {
        v.rt_glass_grime = Clamp(f, 0.0f, 2.0f);
    } else if (key == "rt_reflect_sharp") {
        v.rt_reflect_sharp = i != 0;
    } else if (key == "rt_gi_eye_max") {
        v.rt_gi_eye_max = Clamp(f, 1.0f, 16.0f);
    } else if (key == "rt_gi_eye_min") {
        v.rt_gi_eye_min = Clamp(f, 0.25f, 1.0f);
    } else if (key == "rt_glare" || key == "rt_gi_glare") {
        v.rt_glare = key == "rt_glare" ? i != 0 : f > 0.0f;
    } else if (key == "rt_path") {
        v.rt_path = i != 0;
    } else if (key == "rt_precise_ray_origins") {
        v.rt_precise_ray_origins = i != 0;
    } else if (key == "rt_precise_reflection_origins") {
        v.rt_precise_reflection_origins = i != 0;
    } else if (key == "rt_path_denoiser") {
#ifdef BB_NRD
        if (i == 2) {
            v.rt_path_denoiser = 2;
            return;
        }
#endif
        v.rt_path_denoiser = std::clamp(i, 0, 1);
    } else if (key == "rt_close_bounces") {
        v.rt_close_bounces = i != 0;
    } else if (key == "rt_half_bounce") {
        v.rt_half_bounce = i != 0;
    } else if (key == "rt_extra_indirect") {
        v.rt_extra_indirect = i != 0;
    } else if (key == "rt_extra_rough") {
        v.rt_extra_rough = i != 0;
    } else if (key == "rt_fog_quality") {
        v.rt_fog_quality = std::clamp(i, 0, FogQualityCount - 1);
    } else if (key == "rt_high_res_fog") {
        v.rt_fog_quality = i == 0 ? 2 : FogQualityCount - 1;
    } else if (key == "rt_path_view") {
        v.rt_path_view = std::clamp(i, 0, 5); // set by BB_RT_PATH_VIEW or tests, never saved
    } else if (key == "rt_water") {
        v.rt_water = i != 0;
    } else if (key == "rt_water_debug") { // env only, not saved
        v.rt_water_debug = std::clamp(i, 0, 6);
    } else if (key == "rt_measure_baked") { // env only, not saved
        v.rt_measure_baked = i != 0;
    } else if (key == "mute_unfocused") {
        v.mute_unfocused = i != 0;
    } else if (key == "button_prompts") {
        v.button_prompts = value == "playstation" ? PromptsPlayStation
                         : value == "keyboard"    ? PromptsKeyboard
                         : value == "xbox"        ? PromptsXbox
                         : value == "switch"      ? PromptsSwitch
                                                  : PromptsAuto;
    } else if (key == "fsr4_auto_exposure") {
        v.fsr4_auto_exposure = i != 0;
    } else if (key == "fsr4_invert_jitter") {
        v.fsr4_invert_jitter = i != 0;
    } else if (key == "model_lod") {
        v.model_lod = std::clamp(i, -2, 2);
    } else if (key == "live_resolution") {
        v.live_resolution = value == "auto" ? -1 : std::clamp(i, 0, 1);
    } else if (key == "hud_position") {
        v.hud_position = std::clamp(i, 0, 100);
    } else if (key == "sharp_ui") {
        v.sharp_ui = i != 0;
    } else if (key == "fov") {
        v.fov = std::clamp(i, FovMin, FovMax);
    } else if (key == "fps_mode") {
        for (int m = 0; m < FpsModeCount; ++m) {
            if (value == FpsModeNames[m]) v.fps_mode = m;
        }
    } else if (key == "frame_cap") {
        v.frame_cap = value.empty() ? FrameCapAuto : std::max(i, 0);
    } else if (key == "output_res") {
        for (int r = 0; r < OutputCount; ++r) {
            if (value == std::to_string(OutputWidths[r]) + "x" + std::to_string(OutputHeights[r])) {
                v.output_res = r;
            }
        }
    } else {
        for (int e = 0; e < EffectCount; ++e) {
            if (key == Effects[e].key) {
                v.effects[e] = i != 0;
            }
        }
    }
}

} // namespace

Values& Get() {
    static Values values;
    return values;
}

void SelectLightSampling(LightSampling mode) {
    std::scoped_lock lock{pt_mutex};
    if (mode == LightSampling::Standard || mode == LightSampling::Probabilistic) {
        saved_light_sampling = mode;
#ifdef BB_PT_PUBLIC
    } else {
        return;
#endif
    }
    Get().rt_light_sampling = mode;
}

LightSampling RegularLightSampling() {
    std::scoped_lock lock{pt_mutex};
    return saved_light_sampling.value_or(DefaultLightSampling);
}

void RestoreRegularLightSampling() {
    std::scoped_lock lock{pt_mutex};
    Get().rt_light_sampling = saved_light_sampling.value_or(DefaultLightSampling);
}

void SelectPtQuality(PtQuality quality) {
    std::scoped_lock lock{pt_mutex};
    auto& v = Get();
    if (v.rt_quality == PtQuality::Custom) custom_pt = ReadPtQuality(v);

    const auto index = static_cast<size_t>(quality);
    if (index < std::size(PtProfiles)) {
        ApplyPtQuality(v, PtProfiles[index]);
        v.rt_quality = quality;
    } else {
        if (custom_pt) ApplyPtQuality(v, *custom_pt);
        v.rt_quality = PtQuality::Custom;
    }
}

void Load() {
    auto& v = Get();
    v.fsr4_fallback_source = -1;
    v.upscaler_request = 0;
    v.fsr4_problem = nullptr;
    v.fg401_fallback = -1;
    v.fg401_fallback_source = -1;
    v.frame_gen_hdr = false;
    v.frame_gen_problem = nullptr;
    v.fg401_problem = nullptr;
    v.fg402_problem = nullptr;
    v.fsr411_backend = Fsr411Vulkan;
    v.fsr41_version = UpscalerFsr412;
    v.fsr4_method_problem = nullptr;
    v.object_motion_cache = false;
    v.fsr_compatibility_options = false;
    for (int e = 0; e < EffectCount; ++e) {
        v.effects[e] = Effects[e].default_on;
    }
    // Before the file: what the launcher started the game with (older bbport.ini files have no
    // fps_mode / frame_cap yet).
    if (const char* fps = std::getenv("BB_FPS")) Set(v, "fps_mode", fps);
    if (const char* cap = std::getenv("BB_FPS_LIMIT")) Set(v, "frame_cap", cap);
    // Start from the old defaults so partial legacy files retain their original behavior.
    static const Values defaults;
    ApplyPtQuality(v, ReadPtQuality(defaults));
    v.rt_fog_physics_area = defaults.rt_fog_physics_area.load();
    v.rt_fog_slow_offscreen = defaults.rt_fog_slow_offscreen.load();
    v.rt_fog_pair_near_layers = defaults.rt_fog_pair_near_layers.load();
    v.rt_fog_parallel_filter = defaults.rt_fog_parallel_filter.load();
    v.rt_fog_rest = defaults.rt_fog_rest.load();
    v.rt_manual_static_foliage = defaults.rt_manual_static_foliage.load();
    v.rt_precise_ray_origins = defaults.rt_precise_ray_origins.load();
    v.rt_precise_reflection_origins = defaults.rt_precise_reflection_origins.load();
    v.rt_path_denoiser = defaults.rt_path_denoiser.load();
    v.rt_active_denoiser = ActiveDenoiser::Inactive;
    v.rt_active_light_sampling = LightSampling::Standard;
    v.rt_stable_reflections = defaults.rt_stable_reflections.load();
    v.rt_prioritize_sharp_reflections = defaults.rt_prioritize_sharp_reflections.load();
    v.rt_glass_reflect = defaults.rt_glass_reflect.load();
    v.rt_glass_grime = defaults.rt_glass_grime.load();
    v.rt_rr_problem = nullptr;
    v.rt_nrd_problem = nullptr;
#ifndef BB_PT_PUBLIC
    v.rt_restir_sky_gain = 1.0f;
    v.rt_debug_combined_lamp_core = false;
    v.rt_debug_lamp_grid = defaults.rt_debug_lamp_grid.load();
    v.rt_debug_indirect_lamp_candidates = defaults.rt_debug_indirect_lamp_candidates.load();
    v.rt_debug_bounce_roulette = defaults.rt_debug_bounce_roulette.load();
    v.rt_debug_share_cell_ray = defaults.rt_debug_share_cell_ray.load();
    v.rt_debug_leaf_direct = defaults.rt_debug_leaf_direct.load();
    v.rt_debug_direct_materials = defaults.rt_debug_direct_materials.load();
    v.rt_debug_direct_reflect = defaults.rt_debug_direct_reflect.load();
    v.rt_debug_direct_sharp = defaults.rt_debug_direct_sharp.load();
    v.rt_debug_rough_estimate = defaults.rt_debug_rough_estimate.load();
    v.rt_debug_lean_fog = defaults.rt_debug_lean_fog.load();
    v.rt_debug_main_pipeline = defaults.rt_debug_main_pipeline.load();
    v.rt_active_main_pipeline = defaults.rt_active_main_pipeline.load();
    v.rt_debug_reflection_pipeline = defaults.rt_debug_reflection_pipeline.load();
    v.rt_active_reflection_pipeline = defaults.rt_active_reflection_pipeline.load();
    v.rt_debug_selective_origins = defaults.rt_debug_selective_origins.load();
    v.ResetIndirectLighting();
#ifdef BB_SHARC
    v.rt_debug_sharc = false;
    v.rt_debug_sharc_shared = false;
    v.rt_debug_sharc_early = false;
    v.rt_active_sharc = false;
    v.rt_active_sharc_shared = false;
    v.rt_sharc_problem = nullptr;
#endif
#endif
#ifdef BB_NRD
    v.rt_nrd_reflections_active = false;
#endif
    v.rt_keep_game_fog = defaults.rt_keep_game_fog.load();
    v.post.style = v.post.tone = 0;
    v.post.compare = false;
    v.post.split = false;
    v.post.strong_realism = false;
    v.post.graded = false;
    v.post.sharpness = 0;
    v.post.sharpened = false;
    for (auto& strength : v.post.strength) strength = 100;
    std::optional<PtQuality> quality;
    std::optional<LightSampling> light_sampling;
    bool has_rt_settings = false;
    bool has_custom_values = false;
    bool has_fog_quality = false;
    // Older slider values map to on when positive. Saving writes the switches as 0 or 1.
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            const auto key = text.substr(0, eq);
            const auto value = text.substr(eq + 1);
            if (key == "rt_quality") {
                quality = ParsePtQuality(value);
                continue;
            }
            if (key == "rt_light_sampling") {
                if (value == "standard") light_sampling = LightSampling::Standard;
                if (value == "probabilistic") light_sampling = LightSampling::Probabilistic;
                continue;
            }
            if (key == "rt_stable_reflections") {
                v.rt_stable_reflections = std::strtoll(value.c_str(), nullptr, 10) != 0;
                continue;
            }
            if (key == "rt_prioritize_sharp_reflections") {
                v.rt_prioritize_sharp_reflections = std::strtoll(value.c_str(), nullptr, 10) != 0;
                continue;
            }
            if (key == "rt_manual_static_foliage") {
                Set(v, key, value);
                continue;
            }
            if (ReadFogPreferences(v, key, value)) continue;
            // Session-only switches from older files must not select the Custom preset.
            if (key.starts_with("rt_debug_")) continue;
            // An explicit fog level takes precedence regardless of INI order.
            if (key == "rt_high_res_fog" && has_fog_quality) continue;
            has_fog_quality |= key == "rt_fog_quality";
            // Independent preferences alone still use the default quality preset.
            has_rt_settings |= key.starts_with("rt_") && key != "rt_precise_ray_origins" &&
                               key != "rt_precise_reflection_origins";
            has_custom_values |= key == "rt_bounce_count" || key == "rt_reflect_rays" ||
                                 key == "rt_reflect_bounces" || key == "rt_half_bounce" ||
                                 key == "rt_close_bounces" || key == "rt_lamp_rays" ||
                                 key == "rt_fog" || key == "rt_reactive_mist" ||
                                 key == "rt_fog_physics" || key == "rt_extra_indirect" ||
                                 key == "rt_extra_rough" || key == "rt_high_res_fog" ||
                                 key == "rt_fog_quality" || key == "rt_foliage" ||
                                 key == "rt_leaf_light" || key == "rt_foliage_solid";
            Set(v, key, value);
        }
        std::fclose(file);
        std::printf("Settings: %s\n", Path());
    }
    custom_pt.reset();
    if (has_custom_values) custom_pt = ReadPtQuality(v);
    v.rt_quality = PtQuality::High;
    SelectPtQuality(quality.value_or(has_rt_settings ? PtQuality::Custom : PtQuality::High));
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("BB_UPSCALER")) {
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"BB_FSR_SHARPNESS", "sharpness"},        {"BB_JITTER", "jitter"},
        {"BB_REACTIVE", "reactive"},              {"BB_REACTIVE_SCALE", "reactive_scale"},
        {"BB_REACTIVE_THRESHOLD", "reactive_threshold"}, {"BB_REACTIVE_MAX", "reactive_max"},
        {"BB_UPSCALE_PRESET", "preset"},            {"BB_OBJECT_MOTION", "object_motion"},
        {"BB_RT_SHADOWS", "rt_shadows"},
        {"BB_RT_PLAYER_LIGHT_OFF", "rt_player_light_off"},
        {"BB_RT_LAMP_CORE_CHARACTERS", "rt_lamp_core_characters"},
        {"BB_RT_FILL_LIGHTS_OFF", "rt_fill_lights_off"},
        {"BB_RT_KEEP_PLACED_LIGHTS", "rt_keep_placed_lights"},
        {"BB_RT_LIGHT_SPRITES", "rt_light_sprites"},
        {"BB_RT_LIT_SPRITE_TINT", "rt_lit_sprite_tint"},
        {"BB_RT_SPRITE_LIGHT_FLICKER", "rt_sprite_light_flicker"},
        {"BB_RT_FOG", "rt_fog"},                   {"BB_RT_REACTIVE_MIST", "rt_reactive_mist"},
        {"BB_RT_FOG_PHYSICS", "rt_fog_physics"},   {"BB_RT_FOG_DENSITY", "rt_fog_density"},
        {"BB_RT_FOG_HEIGHT", "rt_fog_height"},     {"BB_RT_FOG_WIND", "rt_fog_wind"},
        {"BB_RT_FOG_FORWARD", "rt_fog_forward"},   {"BB_RT_FOG_AMBIENT", "rt_fog_ambient"},
        {"BB_RT_FOG_SUN", "rt_fog_sun"},           {"BB_RT_FOG_LAMPS", "rt_fog_lamps"},
        {"BB_RT_FOG_DISTANCE", "rt_fog_distance"},
        {"BB_RT_FOG_VIEW", "rt_fog_view"},
        {"BB_RT_FOG_REST", "rt_fog_rest"},
        {"BB_RT_FOG_PUFF_DENSITY", "rt_fog_puff_density"},
        {"BB_RT_FOG_SMOKE_AMOUNT", "rt_fog_smoke_amount"}, {"BB_RT_FOG_WINDOW_BEAM", "rt_fog_window_beam"},
        {"BB_RT_FOG_SHAPE_FILL", "rt_fog_shape_fill"},
        {"BB_RT_FOG_MIST_HEIGHT", "rt_fog_mist_height"}, {"BB_RT_FOG_GAME", "rt_fog_game"},
        {"BB_RT_FOG_FAR_DENSITY", "rt_fog_far_density"}, {"BB_RT_FOG_FAR_START", "rt_fog_far_start"},
        {"BB_RT_FOG_FAR_HEIGHT", "rt_fog_far_height"}, {"BB_RT_FOG_FAR_MAX", "rt_fog_far_max"},
        {"BB_RT_FOG_FAR_SKY", "rt_fog_far_sky"},   {"BB_RT_FOG_FAR_SUN", "rt_fog_far_sun"},
        {"BB_RT_FOG_FAR_LIGHTS", "rt_fog_far_lights"},
        {"BB_RT_FOG_WIND_FOLLOW", "rt_fog_wind_follow"}, {"BB_RT_FOG_DETAIL", "rt_fog_detail"},
        {"BB_RT_FOG_WISP_STYLE", "rt_fog_wisp_style"},
        {"BB_RT_FOG_MIST_DETAIL", "rt_fog_mist_detail"},
        {"BB_RT_FOG_MIST_DETAIL_SIZE", "rt_fog_mist_detail_size"},
        {"BB_RT_FOG_WORLEY", "rt_fog_worley"},
        {"BB_RT_FOG_STRINGY", "rt_fog_stringy"},
        {"BB_RT_FOG_LEVEL_DENSITY", "rt_fog_level_density"},
        {"BB_RT_FOG_LEVEL_REACH", "rt_fog_level_reach"},
        {"BB_RT_FOG_LEVEL_HEIGHT", "rt_fog_level_height"},
        {"BB_RT_FOG_LEVEL_OFFSET", "rt_fog_level_offset"},
        {"BB_RT_FOG_LEVEL_WIND", "rt_fog_level_wind"},
        {"BB_RT_FOG_LEVEL_DENSE", "rt_fog_level_dense"},
        {"BB_RT_FOG_FORWARD_SHARE", "rt_fog_forward_share"},
        {"BB_RT_FOG_BEAM_DUST", "rt_fog_beam_dust"},
        {"BB_RT_FOG_FAR_FLOOR_ON", "rt_fog_far_floor_on"},
        {"BB_RT_FOG_FAR_FLOOR", "rt_fog_far_floor"},
        {"BB_RT_FOG_FAR_OVER_SKY", "rt_fog_far_over_sky"},
        {"BB_RT_MEASURE", "rt_measure_baked"},    {"BB_RT_BOUNCES", "rt_bounce_count"},
        {"BB_RT_GI_EYE", "rt_gi_eye"},
        {"BB_RT_GI_GLARE", "rt_gi_glare"},
        {"BB_RT_GI_EYE_MAX", "rt_gi_eye_max"},
        {"BB_RT_GI_CAMERA_LIGHT_OFF", "rt_gi_camera_light_off"},
        {"BB_RT_REFLECT", "rt_reflect"},          {"BB_RT_REFLECT_STRENGTH", "rt_reflect_strength"},
        {"BB_RT_REFLECT_RAYS", "rt_reflect_rays"}, {"BB_RT_REFLECT_METAL", "rt_reflect_metal"},
        {"BB_RT_SHARP_METAL", "rt_sharp_metal"},
        {"BB_RT_REFLECT_BOUNCES", "rt_reflect_bounces"},
        {"BB_RT_GLASS_REFRACTION", "rt_glass_refraction"},
        {"BB_RT_GLASS_THROUGH", "rt_glass_through"},
        {"BB_RT_GLASS_SEE_THROUGH", "rt_glass_see_through"},
        {"BB_RT_GLASS_REFLECT", "rt_glass_reflect"},
        {"BB_RT_GLASS_GRIME", "rt_glass_grime"},
        {"BB_RT_REFLECT_SHARP", "rt_reflect_sharp"},
        {"BB_RT_LEAF_LIGHT", "rt_leaf_light"},
        {"BB_RT_FOLIAGE_SOLID", "rt_foliage_solid"},
        {"BB_RT_PATH", "rt_path"},
        {"BB_RT_PATH_DENOISER", "rt_path_denoiser"},
        {"BB_RT_CLOSE_BOUNCES", "rt_close_bounces"},
        {"BB_RT_HALF_BOUNCE", "rt_half_bounce"},
        {"BB_RT_EXTRA_INDIRECT", "rt_extra_indirect"},
        {"BB_RT_EXTRA_ROUGH", "rt_extra_rough"},
        {"BB_RT_PATH_VIEW", "rt_path_view"},
        {"BB_RT_WATER", "rt_water"},
        {"BB_RT_WATER_DEBUG", "rt_water_debug"},
        {"BB_RT_METAL_REFLECTIONS", "rt_metal_reflections"},
        {"BB_RT_GLARE", "rt_glare"},
        {"BB_RT_GLASS_REFRACTION_ON", "rt_glass_refraction_on"},
        {"BB_RT_FIRE_FLICKER", "rt_fire_flicker"},
        {"BB_FRAME_GEN", "frame_gen"},              {"BB_FRAME_GEN_MULTIPLIER", "frame_gen_multiplier"},
        {"BB_FRAME_GEN_FIT_DISPLAY", "frame_gen_fit_display"},
    };
    if (const char* fog_quality = std::getenv("BB_RT_FOG_QUALITY")) {
        Set(v, "rt_fog_quality", fog_quality);
    } else if (const char* high_res_fog = std::getenv("BB_RT_HIGH_RES_FOG")) {
        Set(v, "rt_high_res_fog", high_res_fog);
    }
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env)) {
            Set(v, key, value);
        }
    }
    // Keep the requested sampling preference independent of the startup denoiser.
    {
        std::scoped_lock lock{pt_mutex};
        saved_light_sampling = light_sampling;
        v.rt_light_sampling = light_sampling.value_or(DefaultLightSampling);
    }
    // Direct engine launches retain the explicit A/B overrides. Launcher starts refresh
    // their derived environment from this file in run.py, including after an overlay restart.
    const char* shared = std::getenv("BB_SHARED_GRAPHICS_CONFIG");
    if (!shared || std::strcmp(shared, "1") != 0) {
        if (const char* native = std::getenv("BB_FSR411_NATIVE")) {
            v.fsr411_backend = native[0] == '1' ? Fsr411Dx12 : Fsr411Vulkan;
        }
        if (const char* backend = std::getenv("BB_FSR411_BACKEND")) {
            Set(v, "fsr411_backend", backend);
        }
        if (const char* cache = std::getenv("BB_OBJECT_MOTION_CACHE")) {
            Set(v, "object_motion_cache", cache);
        }
    }
    v.startup_preset = v.preset;
    if (v.upscaler == UpscalerFsr411 || v.upscaler == UpscalerFsr412) v.fsr41_version = v.upscaler.load();
    v.startup_upscaler = v.upscaler;
    v.startup_object_motion = v.object_motion;
    v.startup_fsr411_backend = v.fsr411_backend;
    v.active_fsr411_backend = v.fsr411_backend.load();
    v.startup_object_motion_cache = v.object_motion_cache;
    for (int e = 0; e < EffectCount; ++e) {
        v.startup_effects[e] = v.effects[e];
    }
    v.startup_model_lod = v.model_lod;
    // One menu switch (and F10) turns path tracing on; the RT scene has no other use. The saved
    // rt_shadows prepares the scene at game start (the forced LOD patch) and stays on once path
    // tracing has been saved on, so the switch works live. The live rt_shadows follows rt_path.
    v.startup_rt_shadows = v.rt_shadows;
    v.rt_path = v.rt_path && v.rt_shadows;
    v.rt_shadows = v.rt_path.load();
    v.startup_output_res = v.output_res;
    v.startup_hud_position = v.hud_position;
    v.startup_fov = v.fov;
    v.startup_fps_mode = v.fps_mode;
    v.startup_frame_cap = v.frame_cap;
    v.startup_live_resolution = v.live_resolution;
    v.startup_rr_priority = RrPriority();
    // Record the selection before hardware checks can trigger a fallback.
    std::printf("PT build: %s, diagnostics=%s\n", BbPtLog::Build,
                BbPtLog::Detailed() ? "detailed" : "basic");
    std::printf("PT settings: enabled=%d quality=%s denoiser=%s upscaler=%s preset=%s "
                "bounces=%d reflections=%d water=%d fog=%d\n",
                int(v.rt_path.load()), PtQualityNames[static_cast<size_t>(v.rt_quality.load())].data(),
                RequestedDenoiserName(v.rt_path_denoiser), UpscalerName(v.upscaler), PresetName(v.preset),
                v.rt_bounce_count.load(), int(v.rt_reflect.load()), int(v.rt_water.load()),
                int(v.rt_fog.load()));
}

void ConfigureUpscalerSupport(bool fsr4, bool fsr411, const char* fsr411_problem) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr411_supported = fsr411;
    static std::string method_problem;
    method_problem = fsr411 ? "" : fsr411_problem ? fsr411_problem :
        "GPU/driver does not support the selected FSR 4.1.1 method";
    v.fsr411_problem = method_problem.empty() ? nullptr : method_problem.c_str();
    const int requested = v.upscaler;
    if ((requested == UpscalerFsr4 && !v.fsr4_supported) ||
        (requested == UpscalerFsr411 && !v.fsr411_supported)) {
        static std::string kept;
        kept = requested == UpscalerFsr411 && fsr411_problem ? fsr411_problem :
            "GPU/driver does not support the selected FSR 4 shaders";
        std::printf("Upscaler: %s unavailable: %s; falling back to FSR 3.1 before the first frame\n",
                    UpscalerName(requested), kept.c_str());
        kept += "; using FSR 3.1";
        v.fsr4_problem = kept.c_str();
        UpscalerFailure(requested);
    }
}

void ConfigureFsr412Replay(bool supported, const char* problem) {
    auto& v = Get();
    static std::string kept_problem;
    kept_problem = supported ? "" : problem ? problem : "FSR 4.1.2 replay unavailable";
    v.fsr412_problem = supported ? nullptr : kept_problem.c_str();
    v.fsr412_replay_supported = supported;
    if (v.upscaler == UpscalerFsr412 && !supported) {
        static std::string kept;
        kept = kept_problem;
        std::printf("Upscaler: %s unavailable: %s; falling back to FSR 3.1 before the first frame\n",
                    UpscalerName(UpscalerFsr412), kept.c_str());
        kept += "; using FSR 3.1";
        v.fsr4_problem = kept.c_str();
        UpscalerFailure(UpscalerFsr412);
    }
}

void SelectUpscaler(int provider) {
    auto& v = Get();
    provider = std::clamp(provider, int(UpscalerOff), UpscalerCount - 1);
    const bool retry = v.upscaler != provider || v.fsr4_fallback_source >= 0;
    v.upscaler = provider;
    if (retry) {
        v.fsr4_fallback_source = -1;
        ++v.upscaler_request;
    }
}

void UpscalerFailure(int provider) {
    auto& v = Get();
    if (IsFsr4(provider) && v.upscaler == provider) v.fsr4_fallback_source = provider;
}

void ConfigureFg401Support(bool available, const char* problem, int provider) {
    auto& v = Get();
    auto& supported = provider == FrameGenFsr402 ? v.fg402_supported : v.fg401_supported;
    auto& message = provider == FrameGenFsr402 ? v.fg402_problem : v.fg401_problem;
    supported = available;
    static std::string kept[2];
    auto& text = kept[provider == FrameGenFsr402];
    text = problem ? problem : "";
    message = available || text.empty() ? nullptr : text.c_str();
}

void SelectFrameGen(int provider) {
    auto& v = Get();
    v.frame_gen = provider;
    v.fg401_fallback = -1;
    v.fg401_fallback_source = -1;
    v.frame_gen_problem = nullptr;
}

void FrameGenFailure(int provider, const char* problem) {
    auto& v = Get();
    if (IsMlFrameGen(provider)) {
        ConfigureFg401Support(false, problem, provider);
        v.fg401_fallback_source = provider;
        v.fg401_fallback = FrameGenFsr3;
        v.frame_gen_problem = "ML-FG failed; FSR 3.1 FG active.";
    } else if (IsMlFrameGen(v.frame_gen)) {
        v.fg401_fallback_source = v.frame_gen.load();
        v.fg401_fallback = FrameGenOff;
        v.frame_gen_problem = "Frame generation unavailable; FG off.";
    } else {
        // Existing DLSS / FSR 3.1 fallback policy.
        static std::string kept;
        kept = problem ? problem : "Frame generation failed.";
        v.frame_gen_problem = kept.c_str();
        v.frame_gen = provider == FrameGenDlss ? FrameGenFsr3 : FrameGenOff;
    }
}

void ConfigureDlssSupport(bool available, const char* problem) {
    auto& v = Get();
    v.dlss_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        std::printf("Upscaler: DLSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "bbport_dlss.dll or nvngx_dlss.dll missing" : kept.c_str());
        v.upscaler = UpscalerFsr3;
    }
}

void ConfigureRtSupport(bool available, const char* problem) {
    auto& v = Get();
    v.rt_supported = available;
    v.rt_problem = available ? nullptr : problem;
    if (v.rt_shadows && !available) {
        std::printf("RT shadows: unavailable (%s); off\n", problem ? problem : "unknown");
        v.rt_shadows = false;
        v.rt_path = false;
    }
}

bool FixedRenderSession() {
    const char* size = std::getenv("BB_RENDER_RES");
    return size && size[0];
}

bool RrPriority() {
    const auto& v = Get();
    if (!v.rt_path || !v.rt_shadows || v.rt_path_denoiser != 1 || v.upscaler != UpscalerDlss ||
        Ultrawide(v.output_res)) return false;
    // The runner recalculates automatic sizes on restart. Explicit test overrides stay fixed.
    const char* live = std::getenv("BB_LIVE_RES");
    const char* automatic = std::getenv("BB_AUTO_RENDER_RES");
    return !(live && std::strcmp(live, "0") == 0) &&
           (!FixedRenderSession() || (automatic && std::strcmp(automatic, "1") == 0));
}

int RenderPreset() {
    const auto& v = Get();
    return FixedRenderSession() ? v.startup_preset :
        v.upscaler == UpscalerTaa ? NativeAA : v.preset.load();
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    const bool rr = RrPriority();
    if (rr && FixedRenderSession()) return true;
    if (rr != v.startup_rr_priority && v.sharp_ui &&
        OutputWidths[v.output_res] > 1920) return true;
    // TAA needs the live path (native guest targets): run.sh selects it on restart. Ultrawide
    // outputs patch the camera and HUD at startup.
    if (Ultrawide(v.output_res) != Ultrawide(v.startup_output_res)) return true;
    if (Ultrawide(v.output_res) && v.hud_position != v.startup_hud_position) return true;
    return FixedRenderSession() &&
        (v.preset != v.startup_preset || v.output_res != v.startup_output_res ||
         (v.upscaler == UpscalerOff) != (v.startup_upscaler == UpscalerOff) ||
         (v.upscaler == UpscalerTaa) != (v.startup_upscaler == UpscalerTaa));
}

bool FsrSettingsNeedRestart() {
    const auto& v = Get();
    const bool fsr_now = v.upscaler == UpscalerFsr3 || IsFsr4(v.upscaler);
    const bool fsr_start = v.startup_upscaler == UpscalerFsr3 || IsFsr4(v.startup_upscaler);
    return v.object_motion_cache != v.startup_object_motion_cache ||
        (v.object_motion_cache &&
         (fsr_now && v.object_motion) != (fsr_start && v.startup_object_motion));
}

void Save() {
    std::scoped_lock lock{pt_mutex};
    const auto& v = Get();
    const auto quality = v.rt_quality.load();
    const auto saved_pt = quality == PtQuality::Custom
                              ? ReadPtQuality(v)
                              : custom_pt.value_or(PtProfiles[static_cast<size_t>(quality)]);
    FILE* file = std::fopen(Path(), "w");
    if (!file) {
        std::printf("Settings: cannot write %s\n", Path());
        return;
    }
    std::fprintf(file,
                 "# bbport settings (in-game menu: Insert / L3+R3)\n"
                 "upscaler=%s\npreset=%d\nsharpen=%d\nsharpness=%.2f\njitter=%d\n"
                 "reactive=%d\nobject_motion=%d\nreactive_scale=%.2f\nreactive_threshold=%.2f\nreactive_max=%.2f\n"
                 "debug_view=%d\nfsr4_auto_exposure=%d\nfsr4_invert_jitter=%d\n"
                 "rt_quality=%s\nrt_shadows=%d\nrt_foliage=%d\n"
                 "rt_player_light_off=%d\n"
                 "rt_lamp_core_characters=%d\n"
                 "rt_lamp_rays=%d\n"
                 "rt_keep_placed_lights=%d\nrt_fill_lights_off=%d\n"
                 "rt_lit_sprite_tint=%.2f\n"
                 "rt_light_sprites=%d\n"
                 "rt_fire_flicker=%d\n"
                 "rt_fog=%d\nrt_reactive_mist=%d\nrt_fog_physics=%d\n"
                 "rt_fog_density=%.4f\nrt_fog_height=%.2f\nrt_fog_wind=%.2f\n"
                 "rt_fog_forward=%.2f\nrt_fog_ambient=%.2f\nrt_fog_sun=%.2f\nrt_fog_lamps=%.2f\n"
                 "rt_fog_distance=%.1f\nrt_fog_colour_r=%.3f\nrt_fog_colour_g=%.3f\n"
                 "rt_fog_colour_b=%.3f\n"
                 "rt_fog_puff_density=%.3f\n"
                 "rt_fog_smoke_amount=%.3f\nrt_fog_window_beam=%.2f\n"
                 "rt_fog_shape_fill=%.3f\nrt_fog_mist_height=%.2f\n"
                 "rt_fog_game=%.2f\nrt_keep_game_fog=%d\n"
                 "rt_fog_far_density=%.4f\nrt_fog_far_start=%.1f\nrt_fog_far_height=%.1f\n"
                 "rt_fog_far_max=%.2f\nrt_fog_far_sky=%.2f\nrt_fog_far_sun=%.2f\n"
                 "rt_fog_far_lights=%.2f\nrt_fog_far_colour_r=%.3f\nrt_fog_far_colour_g=%.3f\n"
                 "rt_fog_far_colour_b=%.3f\n"
                 "rt_fog_wind_follow=%.2f\nrt_fog_detail=%.2f\nrt_fog_wisp_style=%d\n"
                 "rt_fog_mist_detail=%.2f\nrt_fog_mist_detail_size=%.1f\nrt_fog_worley=%d\n"
                 "rt_fog_stringy=%.2f\n"
                 "rt_fog_level_density=%.4f\nrt_fog_level_reach=%.1f\n"
                 "rt_fog_level_height=%.2f\nrt_fog_level_offset=%.2f\n"
                 "rt_fog_level_wind=%.2f\n"
                 "rt_fog_level_dense=%.2f\n"
                 "rt_fog_forward_share=%.2f\nrt_fog_beam_dust=%.4f\n"
                 "rt_fog_far_floor_on=%d\nrt_fog_far_floor=%.1f\nrt_fog_far_over_sky=%.2f\n"
                 "rt_bounce_count=%d\n"
                 "rt_gi_eye=%d\nrt_gi_eye_max=%.2f\nrt_gi_eye_min=%.2f\n"
                 "rt_eye_bias=%.2f\nrt_eye_recovery=%.2f\nrt_eye_knee=%.2f\n"
                 "rt_eye_local=%d\nrt_eye_local_strength=%.2f\n"
                 "rt_glare=%d\n"
                 "rt_gi_camera_light_off=%d\n"
                 "rt_reflect=%d\nrt_reflect_strength=%.2f\nrt_reflect_rays=%d\n"
                 "rt_metal_reflections=%d\n"
                 "rt_sharp_metal=%d\n"
                 "rt_glass_through=%d\nrt_glass_see_through=%d\n"
                 "rt_glass_reflect=%.2f\nrt_glass_grime=%.2f\n"
                 "rt_reflect_sharp=%d\n"
                 "rt_leaf_light=%d\n"
                 "rt_path=%d\nrt_precise_ray_origins=%d\n"
                 "rt_precise_reflection_origins=%d\nrt_path_denoiser=%d\n"
                 "rt_reflect_bounces=%d\nrt_glass_refraction_on=%d\n"
                 "rt_water=%d\n"
                 "rt_close_bounces=%d\n"
                 "rt_foliage_solid=%d\nrt_half_bounce=%d\n"
                 "rt_extra_indirect=%d\nrt_extra_rough=%d\nrt_fog_quality=%d\n",
                 UpscalerName(v.upscaler), v.preset.load(), int(v.sharpen.load()),
                 v.sharpness.load(), int(v.jitter.load()), int(v.reactive.load()),
                 int(v.object_motion.load()),
                 v.reactive_scale.load(), v.reactive_threshold.load(), v.reactive_max.load(),
                 v.debug_view.load(),
                 int(v.fsr4_auto_exposure.load()), int(v.fsr4_invert_jitter.load()),
                 PtQualityNames[static_cast<size_t>(quality)].data(),
                 int(v.rt_shadows || v.startup_rt_shadows),
                 int(saved_pt.foliage.rt_foliage),
                 int(v.rt_player_light_off.load()), int(v.rt_lamp_core_characters.load()),
                 std::min(saved_pt.rt_lamp_rays, 1),
                 int(v.rt_keep_placed_lights.load()),
                 int(v.rt_fill_lights_off.load()),
                 v.rt_lit_sprite_tint.load(),
                 int(v.rt_light_sprites.load()),
                 int(v.rt_fire_flicker.load()),
                 int(saved_pt.rt_fog), int(saved_pt.rt_reactive_mist), int(saved_pt.rt_fog_physics),
                 v.rt_fog_density.load(), v.rt_fog_height.load(),
                 v.rt_fog_wind.load(), v.rt_fog_forward.load(), v.rt_fog_ambient.load(),
                 v.rt_fog_sun.load(), v.rt_fog_lamps.load(), v.rt_fog_distance.load(),
                 v.rt_fog_r.load(), v.rt_fog_g.load(), v.rt_fog_b.load(),
                 v.rt_fog_puff_density.load(), v.rt_fog_smoke_amount.load(),
                 v.rt_fog_window_beam.load(),
                 v.rt_fog_shape_fill.load(),
                 v.rt_fog_mist_height.load(), v.rt_fog_game.load(), int(v.rt_keep_game_fog.load()),
                 v.rt_fog_far_density.load(), v.rt_fog_far_start.load(),
                 v.rt_fog_far_height.load(), v.rt_fog_far_max.load(), v.rt_fog_far_sky.load(),
                 v.rt_fog_far_sun.load(), v.rt_fog_far_lights.load(), v.rt_fog_far_r.load(),
                 v.rt_fog_far_g.load(), v.rt_fog_far_b.load(),
                 v.rt_fog_wind_follow.load(), v.rt_fog_detail.load(),
                 v.rt_fog_wisp_style.load(), v.rt_fog_mist_detail.load(),
                 v.rt_fog_mist_detail_size.load(), int(v.rt_fog_worley.load()),
                 v.rt_fog_stringy.load(),
                 v.rt_fog_level_density.load(),
                 v.rt_fog_level_reach.load(), v.rt_fog_level_height.load(),
                 v.rt_fog_level_offset.load(),
                 v.rt_fog_level_wind.load(),
                 v.rt_fog_level_dense.load(),
                 v.rt_fog_forward_share.load(), v.rt_fog_beam_dust.load(),
                 int(v.rt_fog_far_floor_on.load()), v.rt_fog_far_floor.load(),
                 v.rt_fog_far_over_sky.load(),
                 saved_pt.rt_bounce_count, int(v.rt_gi_eye.load()),
                 v.rt_gi_eye_max.load(), v.rt_gi_eye_min.load(),
                 v.rt_eye_bias.load(),
                 v.rt_eye_recovery.load(), v.rt_eye_knee.load(),
                 int(v.rt_eye_local.load()), v.rt_eye_local_strength.load(),
                 int(v.rt_glare.load()),
                 int(v.rt_gi_camera_light_off.load()),
                 int(v.rt_reflect.load()), v.rt_reflect_strength.load(),
                 saved_pt.rt_reflect_rays,
                 int(v.rt_metal_reflections.load()),
                 int(v.rt_sharp_metal.load()),
                 int(v.rt_glass_through.load()), int(v.rt_glass_see_through.load()),
                 v.rt_glass_reflect.load(),
                 v.rt_glass_grime.load(),
                 int(v.rt_reflect_sharp.load()),
                 int(saved_pt.foliage.rt_leaf_light),
                 int(v.rt_path.load()),
                 int(v.rt_precise_ray_origins.load()),
                 int(v.rt_precise_reflection_origins.load()),
                 v.rt_path_denoiser.load(),
                 saved_pt.rt_reflect_bounces, int(v.rt_glass_refraction_on.load()),
                 int(v.rt_water.load()), int(saved_pt.rt_close_bounces),
                 int(saved_pt.foliage.rt_foliage_solid), int(saved_pt.rt_half_bounce),
                 int(saved_pt.rt_extra_indirect), int(saved_pt.rt_extra_rough),
                 saved_pt.rt_fog_quality);
    std::fprintf(file, "rt_fog_physics_area=%d\nrt_fog_slow_offscreen=%d\n"
                       "rt_fog_pair_near_layers=%d\nrt_fog_parallel_filter=%d\nrt_fog_rest=%d\n",
                 v.rt_fog_physics_area.load(), int(v.rt_fog_slow_offscreen.load()),
                 int(v.rt_fog_pair_near_layers.load()), int(v.rt_fog_parallel_filter.load()),
                 int(v.rt_fog_rest.load()));
    std::fprintf(file, "rt_stable_reflections=%d\n", int(v.rt_stable_reflections.load()));
    std::fprintf(file, "rt_prioritize_sharp_reflections=%d\n",
                 int(v.rt_prioritize_sharp_reflections.load()));
    std::fprintf(file, "rt_manual_static_foliage=%d\n", int(v.rt_manual_static_foliage.load()));
    if (saved_light_sampling) {
        std::fprintf(file, "rt_light_sampling=%s\n",
                     *saved_light_sampling == LightSampling::Standard ? "standard" : "probabilistic");
    }
    std::fprintf(file, "post_sharpness=%d\n", v.post.sharpness.load());
    std::fprintf(file, "post_style=%s\npost_tone=%s\n",
                 PostStyles[v.post.style.load()], PostTones[v.post.tone.load()]);
    for (size_t i = 1; i < std::size(PostStyles); ++i) {
        std::fprintf(file, "post_strength_%s=%d\n", PostStyles[i], v.post.strength[i].load());
    }
    for (const Readout& readout : Readouts) {
        std::fprintf(file, "%s=%d\n", readout.key, int((v.*readout.member).load()));
    }
    std::fprintf(file, "fsr411_backend=%s\nobject_motion_cache=%d\n",
                 v.fsr411_backend == Fsr411Dx12 ? "dx12" : "vk",
                 int(v.object_motion_cache.load()));
    std::fprintf(file, "fsr_compatibility_options=%d\n", int(v.fsr_compatibility_options.load()));
    std::fprintf(file, "fsr41_version=%s\n", v.fsr41_version == UpscalerFsr411 ? "fsr411" : "fsr412");
    // Read by patches.py at start.
    for (int e = 0; e < EffectCount; ++e) {
        std::fprintf(file, "%s=%d\n", Effects[e].key, int(v.effects[e].load()));
    }
    std::fprintf(file, "frame_gen=%s\nframe_gen_multiplier=%d\nframe_gen_fit_display=%d\n",
                 FrameGenName(v.frame_gen), v.frame_gen_multiplier.load(),
                 int(v.frame_gen_fit_display.load()));
    std::fprintf(file, "model_lod=%d\noutput_res=%dx%d\n", v.model_lod.load(),
                 OutputWidths[v.output_res], OutputHeights[v.output_res]);
    std::fprintf(file, "mute_unfocused=%d\n", int(v.mute_unfocused.load()));
    static constexpr const char* prompts[PromptsCount] = {"auto", "playstation", "keyboard", "xbox", "switch"};
    std::fprintf(file, "button_prompts=%s\n", prompts[std::clamp(v.button_prompts.load(), 0, PromptsCount - 1)]);
    // Read by run.py at start (hud_layout.py).
    std::fprintf(file, "hud_position=%d\n", v.hud_position.load());
    // Read by run.py and patches.py at start (ui_viewport).
    std::fprintf(file, "sharp_ui=%d\n", int(v.sharp_ui.load()));
    // Read by run.py at start (fov.py).
    std::fprintf(file, "fov=%d\n", v.fov.load());
    // Read by run.py at start (patches.py FPS preset, BB_FPS_LIMIT); the launcher shares them.
    std::fprintf(file, "fps_mode=%s\n", FpsModeNames[std::clamp(v.fps_mode.load(), 0, FpsModeCount - 1)]);
    if (v.frame_cap < 0) {
        std::fprintf(file, "frame_cap=\n");
    } else {
        std::fprintf(file, "frame_cap=%d\n", v.frame_cap.load());
    }
    // Read by run.sh at start.
    std::fprintf(file, "live_resolution=%s\n", v.live_resolution < 0 ? "auto"
                                                  : v.live_resolution ? "1" : "0");
    std::fclose(file);
}

// The fog look's ini keys and ranges, as Set and Save above use them.
const FogLook::Field FogLook::Fields[FogLook::Count] = {
    {"rt_fog_density", 0.0f, 0.5f},
    {"rt_fog_puff_density", 0.0f, 5.0f},
    {"rt_fog_height", 0.1f, 50.0f},
    {"rt_fog_wind", 0.0f, 10.0f},
    {"rt_fog_forward", -0.9f, 0.9f},
    {"rt_fog_ambient", 0.0f, 8.0f},
    {"rt_fog_sun", 0.0f, 8.0f},
    {"rt_fog_lamps", 0.0f, 8.0f},
    {"rt_fog_colour", 0.0f, 1.0f, 3},
    {nullptr, 0.0f, 1.0f},
    {nullptr, 0.0f, 1.0f},
    {"rt_fog_smoke_amount", 0.0f, 4.0f},
    {"rt_fog_window_beam", 0.25f, 32.0f},
    {"rt_fog_shape_fill", 0.01f, 100.0f},
    {"rt_fog_mist_height", 0.0f, 8.0f},
    {"rt_fog_game", 0.0f, 1.0f},
    {"rt_fog_distance", 4.0f, 500.0f},
    {"rt_fog_far_density", 0.0f, 0.5f},
    {"rt_fog_far_start", 0.0f, 2000.0f},
    {"rt_fog_far_height", 0.0f, 2000.0f},
    {"rt_fog_far_max", 0.0f, 1.0f},
    {"rt_fog_far_sky", 0.0f, 8.0f},
    {"rt_fog_far_sun", 0.0f, 8.0f},
    {"rt_fog_far_lights", 0.0f, 8.0f},
    {"rt_fog_far_colour", 0.0f, 1.0f, 3},
    {nullptr, 0.0f, 1.0f},
    {nullptr, 0.0f, 1.0f},
    {"rt_fog_wind_follow", 0.0f, 20.0f},
    {"rt_fog_detail", 0.0f, 1.0f},
    {"rt_fog_wisp_style", 0.0f, 2.0f, 1, true},
    {"rt_fog_mist_detail", 0.0f, 1.0f},
    {"rt_fog_mist_detail_size", 1.0f, 16.0f},
    {"rt_fog_worley", 0.0f, 1.0f, 1, true},
    {"rt_fog_stringy", 0.0f, 1.0f},
    {"rt_fog_level_density", 0.0f, 1.0f},
    {"rt_fog_level_reach", 0.0f, 64.0f},
    {"rt_fog_level_height", 0.05f, 8.0f},
    {"rt_fog_level_offset", -4.0f, 4.0f},
    {"rt_fog_level_wind", 0.0f, 2.0f},
    {"rt_fog_level_dense", 1.0f, 4.0f},
    {"rt_fog_forward_share", 0.0f, 1.0f},
    {"rt_fog_beam_dust", 0.0f, 0.2f},
    {"rt_fog_far_floor_on", 0.0f, 1.0f, 1, true},
    {"rt_fog_far_floor", -5000.0f, 5000.0f},
    {"rt_fog_far_over_sky", 0.0f, 1.0f},
};

float FogLookValue(const Values& v, FogLook::Key key) {
    switch (key) {
    case FogLook::Density: return v.rt_fog_density;
    case FogLook::PuffDensity: return v.rt_fog_puff_density;
    case FogLook::Height: return v.rt_fog_height;
    case FogLook::Wind: return v.rt_fog_wind;
    case FogLook::Forward: return v.rt_fog_forward;
    case FogLook::Ambient: return v.rt_fog_ambient;
    case FogLook::Moon: return v.rt_fog_sun;
    case FogLook::Lamps: return v.rt_fog_lamps;
    case FogLook::ColourR: return v.rt_fog_r;
    case FogLook::ColourG: return v.rt_fog_g;
    case FogLook::ColourB: return v.rt_fog_b;
    case FogLook::SmokeAmount: return v.rt_fog_smoke_amount;
    case FogLook::WindowBeam: return v.rt_fog_window_beam;
    case FogLook::ShapeFill: return v.rt_fog_shape_fill;
    case FogLook::MistHeight: return v.rt_fog_mist_height;
    case FogLook::GameFog: return v.rt_fog_game;
    case FogLook::Distance: return v.rt_fog_distance;
    case FogLook::FarDensity: return v.rt_fog_far_density;
    case FogLook::FarStart: return v.rt_fog_far_start;
    case FogLook::FarHeight: return v.rt_fog_far_height;
    case FogLook::FarMax: return v.rt_fog_far_max;
    case FogLook::FarSky: return v.rt_fog_far_sky;
    case FogLook::FarSun: return v.rt_fog_far_sun;
    case FogLook::FarLights: return v.rt_fog_far_lights;
    case FogLook::FarColourR: return v.rt_fog_far_r;
    case FogLook::FarColourG: return v.rt_fog_far_g;
    case FogLook::FarColourB: return v.rt_fog_far_b;
    case FogLook::WindFollow: return v.rt_fog_wind_follow;
    case FogLook::Detail: return v.rt_fog_detail;
    case FogLook::WispStyle: return float(v.rt_fog_wisp_style.load());
    case FogLook::MistDetail: return v.rt_fog_mist_detail;
    case FogLook::MistDetailSize: return v.rt_fog_mist_detail_size;
    case FogLook::Worley: return v.rt_fog_worley ? 1.0f : 0.0f;
    case FogLook::Stringy: return v.rt_fog_stringy;
    case FogLook::LevelDensity: return v.rt_fog_level_density;
    case FogLook::LevelReach: return v.rt_fog_level_reach;
    case FogLook::LevelHeight: return v.rt_fog_level_height;
    case FogLook::LevelOffset: return v.rt_fog_level_offset;
    case FogLook::LevelWind: return v.rt_fog_level_wind;
    case FogLook::LevelDense: return v.rt_fog_level_dense;
    case FogLook::ForwardShare: return v.rt_fog_forward_share;
    case FogLook::BeamDust: return v.rt_fog_beam_dust;
    case FogLook::FarFloorOn: return v.rt_fog_far_floor_on ? 1.0f : 0.0f;
    case FogLook::FarFloor: return v.rt_fog_far_floor;
    case FogLook::FarOverSky: return v.rt_fog_far_over_sky;
    default: return 0.0f;
    }
}

void SetFogLookValue(Values& v, FogLook::Key key, float value) {
    const auto& field = FogLook::Fields[key];
    const float f = Clamp(value, field.min, field.max);
    const int i = int(std::lround(f));
    switch (key) {
    case FogLook::Density: v.rt_fog_density = f; break;
    case FogLook::PuffDensity: v.rt_fog_puff_density = f; break;
    case FogLook::Height: v.rt_fog_height = f; break;
    case FogLook::Wind: v.rt_fog_wind = f; break;
    case FogLook::Forward: v.rt_fog_forward = f; break;
    case FogLook::Ambient: v.rt_fog_ambient = f; break;
    case FogLook::Moon: v.rt_fog_sun = f; break;
    case FogLook::Lamps: v.rt_fog_lamps = f; break;
    case FogLook::ColourR: v.rt_fog_r = f; break;
    case FogLook::ColourG: v.rt_fog_g = f; break;
    case FogLook::ColourB: v.rt_fog_b = f; break;
    case FogLook::SmokeAmount: v.rt_fog_smoke_amount = f; break;
    case FogLook::WindowBeam: v.rt_fog_window_beam = f; break;
    case FogLook::ShapeFill: v.rt_fog_shape_fill = f; break;
    case FogLook::MistHeight: v.rt_fog_mist_height = f; break;
    case FogLook::GameFog: v.rt_fog_game = f; break;
    case FogLook::Distance: v.rt_fog_distance = f; break;
    case FogLook::FarDensity: v.rt_fog_far_density = f; break;
    case FogLook::FarStart: v.rt_fog_far_start = f; break;
    case FogLook::FarHeight: v.rt_fog_far_height = f; break;
    case FogLook::FarMax: v.rt_fog_far_max = f; break;
    case FogLook::FarSky: v.rt_fog_far_sky = f; break;
    case FogLook::FarSun: v.rt_fog_far_sun = f; break;
    case FogLook::FarLights: v.rt_fog_far_lights = f; break;
    case FogLook::FarColourR: v.rt_fog_far_r = f; break;
    case FogLook::FarColourG: v.rt_fog_far_g = f; break;
    case FogLook::FarColourB: v.rt_fog_far_b = f; break;
    case FogLook::WindFollow: v.rt_fog_wind_follow = f; break;
    case FogLook::Detail: v.rt_fog_detail = f; break;
    case FogLook::WispStyle: v.rt_fog_wisp_style = i; break;
    case FogLook::MistDetail: v.rt_fog_mist_detail = f; break;
    case FogLook::MistDetailSize: v.rt_fog_mist_detail_size = f; break;
    case FogLook::Worley: v.rt_fog_worley = i != 0; break;
    case FogLook::Stringy: v.rt_fog_stringy = f; break;
    case FogLook::LevelDensity: v.rt_fog_level_density = f; break;
    case FogLook::LevelReach: v.rt_fog_level_reach = f; break;
    case FogLook::LevelHeight: v.rt_fog_level_height = f; break;
    case FogLook::LevelOffset: v.rt_fog_level_offset = f; break;
    case FogLook::LevelWind: v.rt_fog_level_wind = f; break;
    case FogLook::LevelDense: v.rt_fog_level_dense = f; break;
    case FogLook::ForwardShare: v.rt_fog_forward_share = f; break;
    case FogLook::BeamDust: v.rt_fog_beam_dust = f; break;
    case FogLook::FarFloorOn: v.rt_fog_far_floor_on = i != 0; break;
    case FogLook::FarFloor: v.rt_fog_far_floor = f; break;
    case FogLook::FarOverSky: v.rt_fog_far_over_sky = f; break;
    default: break;
    }
}

void ApplyGameFogOverride(FogLook::Values& look, bool keep) {
    if (keep) {
        look[FogLook::GameFog] = 1.0f;
        look[FogLook::FarDensity] = 0.0f;
    }
}

FogLook::Values DefaultFogLook() {
    const auto& v = Get();
    FogLook::Values values;
    for (int k = 0; k < FogLook::Count; ++k) {
        values[size_t(k)] = FogLookValue(v, FogLook::Key(k));
    }
    return values;
}

void SetDefaultFogLook(const FogLook::Values& values) {
    auto& v = Get();
    for (int k = 0; k < FogLook::Count; ++k) {
        SetFogLookValue(v, FogLook::Key(k), values[size_t(k)]);
    }
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {"Native AA", "Quality", "Balanced",
                                                       "Performance", "Ultra Performance"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

const char* FrameGenName(int frame_gen) {
    static constexpr const char* names[FrameGenCount] = {"off", "fsr3", "dlss", "fsr401", "fsr402"};
    return names[std::clamp(frame_gen, 0, FrameGenCount - 1)];
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {"off", "fsr3", "fsr4", "fsr411", "taa", "dlss", "fsr412"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

} // namespace BbSettings

void BbPtLog::ReportFrame(unsigned area) {
    // Compare cheap values first. Only a change in the scene, options or actual denoiser
    // formats a line, including the first frame after a fallback or a recovery.
    using namespace BbSettings;
    struct State {
        unsigned area;
        bool enabled, reflections, water, fog;
        int bounces, upscaler, preset, requested, frame_gen;
        PtQuality quality;
        ActiveDenoiser active;
        LightSampling sampling, active_sampling;
#ifdef BB_NRD
        bool nrd_reflections;
#endif
        const char* problem; // The renderer or upscaler returns a static reason for the current frame.
        bool operator==(const State&) const = default;
    };
    const auto& v = Get();
    const int requested = v.rt_path_denoiser.load();
    const char* problem = nullptr;
    if (requested == 1) problem = v.rt_rr_problem.load();
    if (requested == 2) problem = v.rt_nrd_problem.load();
    const State now{area, v.rt_path && v.rt_shadows, v.rt_reflect, v.rt_water, v.rt_fog,
                    v.rt_bounce_count, v.upscaler, v.preset, requested, v.frame_gen,
                    v.rt_quality, v.rt_active_denoiser,
                    v.rt_light_sampling, v.rt_active_light_sampling,
#ifdef BB_NRD
                    v.rt_nrd_reflections_active,
#endif
                    problem};
    static thread_local std::optional<State> previous;
    if (previous && *previous == now) {
        return;
    }
    previous = now;
    const char* filter = "inactive";
    switch (now.active) {
    case ActiveDenoiser::Inactive: break;
    case ActiveDenoiser::BuiltIn: filter = "Built-in"; break;
    case ActiveDenoiser::RayReconstruction: filter = "DLSS Ray Reconstruction"; break;
    case ActiveDenoiser::Unfiltered: filter = "unfiltered"; break;
    case ActiveDenoiser::Nrd:
#ifdef BB_NRD
        filter = "NVIDIA NRD-SH (diffuse)";
        if (now.nrd_reflections) filter = "NVIDIA NRD-SH (diffuse + reflections)";
#endif
        break;
    }
    std::printf("PT state: area=%u enabled=%d quality=%s bounces=%d reflections=%d water=%d "
                "fog=%d upscaler=%s preset=%s frame_gen=%s requested=%s active=%s"
                " sampling=%s active_sampling=%s"
                "%s%s\n",
                now.area, now.enabled, PtQualityNames[static_cast<size_t>(now.quality)].data(),
                now.bounces, now.reflections, now.water, now.fog, UpscalerName(now.upscaler),
                PresetName(now.preset), FrameGenName(now.frame_gen), RequestedDenoiserName(now.requested),
                filter,
                LightSamplingName(now.sampling),
                now.enabled && (now.active == ActiveDenoiser::RayReconstruction ||
                                now.active == ActiveDenoiser::Nrd)
                    ? LightSamplingName(now.active_sampling) : "inactive",
                now.problem ? " reason=" : "", now.problem ? now.problem : "");
}
