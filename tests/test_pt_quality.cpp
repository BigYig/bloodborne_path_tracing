// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_settings.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace {

using namespace BbSettings;
using Profile = std::array<int, 15>;

void Expect(bool success, const char* check) {
    if (!success) {
        std::fprintf(stderr, "PT quality: %s failed\n", check);
        std::exit(1);
    }
}

void Environment(const char* key, const char* value) {
#ifdef _WIN32
    Expect(_putenv_s(key, value ? value : "") == 0, "set environment");
#else
    Expect((value ? setenv(key, value, 1) : unsetenv(key)) == 0, "set environment");
#endif
}

void Check(PtQuality quality, const Profile& profile) {
    const auto& v = Get();
    const Profile actual = {v.rt_bounce_count, v.rt_reflect_rays, v.rt_reflect_bounces,
                            v.rt_half_bounce, v.rt_close_bounces, v.rt_lamp_rays,
                            v.rt_fog, v.rt_reactive_mist, v.rt_fog_physics,
                            v.rt_extra_indirect, v.rt_extra_rough, v.rt_fog_quality,
                            v.rt_foliage, v.rt_leaf_light, v.rt_foliage_solid};
    Expect(v.rt_quality == quality, "selected quality");
    Expect(actual == profile, "active profile values");
}

constexpr bool CheckTiers(int glossy, bool extra, int rough, int mid, int expected_glossy) {
    const auto tiers = ReflectRaysByTier(glossy, extra);
    return tiers.rough == rough && tiers.mid == mid && tiers.glossy == expected_glossy;
}

static_assert(CheckTiers(-1, false, 1, 1, 1) && CheckTiers(-1, true, 1, 1, 1));
static_assert(CheckTiers(2, false, 1, 1, 2) && CheckTiers(2, true, 2, 2, 2));
static_assert(CheckTiers(3, false, 1, 1, 3) && CheckTiers(3, true, 2, 2, 3));
static_assert(CheckTiers(4, false, 1, 2, 4) && CheckTiers(4, true, 2, 3, 4));
static_assert(CheckTiers(99, false, 3, 4, 8) && CheckTiers(99, true, 4, 5, 8));

// Raw light is only denoised if DLSS accepted the guides and evaluated successfully.
static_assert(FrameDenoiser(false, false, false) == ActiveDenoiser::Inactive);
static_assert(FrameDenoiser(false, true, true) == ActiveDenoiser::Inactive);
static_assert(FrameDenoiser(true, false, false) == ActiveDenoiser::BuiltIn);
static_assert(FrameDenoiser(true, true, false) == ActiveDenoiser::Unfiltered);
static_assert(FrameDenoiser(true, true, true) == ActiveDenoiser::RayReconstruction);
static_assert(FrameDenoiser(true, false, false, true) == ActiveDenoiser::Nrd);
static_assert(FrameDenoiser(false, false, false, true) == ActiveDenoiser::Inactive);
static_assert(FrameDenoiser(true, true, false, true) == ActiveDenoiser::Unfiltered);
static_assert(FrameDenoiser(true, true, true, true) == ActiveDenoiser::RayReconstruction);

} // namespace

int main() {
    using enum PtQuality;
    const Profile low = {1, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0};
    const Profile medium = {2, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0, 2, 1, 0, 1};
    const Profile high = {4, 4, 2, 1, 1, 1, 1, 1, 1, 1, 0, 4, 1, 1, 0};
    const Profile ultra = {4, 8, 4, 0, 1, 0, 1, 1, 1, 1, 1, 4, 1, 1, 0};
    const std::string path = "test-pt-quality-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ini";
    struct RemoveIni {
        const std::string& path;
        ~RemoveIni() { std::remove(path.c_str()); }
    } remove_ini{path};
    Environment("BB_CONFIG", path.c_str());
    Environment("BB_RT_PATH_DENOISER", nullptr);

    // An empty settings file selects High without enabling path tracing.
    std::ofstream(path).close();
    Load();
    Check(High, high);
    auto& v = Get();
    Expect(!v.rt_path && !v.rt_shadows, "stock lighting on clean load");
    Expect(v.rt_path_denoiser == 1 && v.rt_active_denoiser == ActiveDenoiser::Inactive,
           "prefer RR without claiming it is running");
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::Probabilistic &&
               v.rt_active_light_sampling == LightSampling::Standard,
           "RR starts with Probabilistic requested and no active frame");
    v.rt_light_sampling = LightSampling::Standard;
    SelectPtQuality(High);
    Expect(v.rt_light_sampling == LightSampling::Standard && v.rt_half_bounce,
           "quality preserves explicit Standard and the default half rate");
    Expect(!v.rt_debug_stable_reflections, "rough reflection stabilization defaults off");
    v.rt_debug_stable_reflections = true;
    Expect(!v.rt_debug_local_fog_flow, "smaller fog physics area defaults off");
    v.rt_debug_local_fog_flow = true;
    Expect(!v.rt_debug_slow_offscreen_fog_light, "slower offscreen fog lighting defaults off");
    v.rt_debug_slow_offscreen_fog_light = true;
    Expect(!v.rt_debug_pair_near_fog_layers, "fewer nearby fog layers defaults off");
    v.rt_debug_pair_near_fog_layers = true;
    Expect(!v.rt_debug_parallel_fog_filter, "parallel fog filter defaults off");
    v.rt_debug_parallel_fog_filter = true;
    Expect(v.rt_debug_gpu_fog_counters, "GPU-local fog counters default on");
    v.rt_debug_gpu_fog_counters = false;
    Expect(v.rt_debug_gpu_scene_light, "GPU-local scene-light counters default on");
    v.rt_debug_gpu_scene_light = false;
    Expect(!v.rt_debug_manual_static_foliage, "static foliage classification defaults to Automatic");
    v.rt_debug_manual_static_foliage = true;
    Expect(!v.rt_debug_combined_lamp_core, "combined lamp shadow checks default off");
    v.rt_debug_combined_lamp_core = true;
    Expect(v.rt_restir_sky_gain == 1.0f, "ReSTIR skylight defaults to 1x");
    v.rt_light_sampling = LightSampling::RestirGi;
    v.rt_active_light_sampling = LightSampling::R2;
    v.rt_restir_sky_gain = 2.0f;
    const auto indirect_is_neutral = [](const Values& values) {
        return values.rt_debug_indirect_strength == 1.0f &&
               values.rt_debug_bounce_brightness == 1.0f && values.rt_debug_bounce_colour == 0.0f &&
               values.rt_debug_sky_bounce == 1.0f && values.rt_debug_sun_bounce == 1.0f &&
               values.rt_debug_lamp_bounce == 1.0f;
    };
    const Values defaults;
    Expect(indirect_is_neutral(defaults) && indirect_is_neutral(v), "indirect lighting defaults");
    v.rt_debug_indirect_strength = 0.5f;
    v.rt_debug_bounce_brightness = 2.0f;
    v.rt_debug_bounce_colour = 0.5f;
    v.rt_debug_sky_bounce = 0.0f;
    v.rt_debug_sun_bounce = 1.5f;
    v.rt_debug_lamp_bounce = 2.0f;
#endif
    Expect(!v.rt_sprite_probe_indirect[0], "no circular particle picked on startup");
    SelectPtQuality(Low);
    Check(Low, low);
    SelectPtQuality(Custom);
    Check(Custom, low);
    SelectPtQuality(Med);
    Check(Med, medium);
    SelectPtQuality(Custom);
    Check(Custom, low);
    SelectPtQuality(Ultra);
    Check(Ultra, ultra);
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::RestirGi && v.rt_restir_sky_gain == 2.0f,
           "quality preserves the sampling and skylight comparison");
    Expect(v.rt_debug_stable_reflections, "quality preserves the rough reflection comparison");
    Expect(v.rt_debug_local_fog_flow, "quality preserves the smaller fog physics comparison");
    Expect(v.rt_debug_slow_offscreen_fog_light, "quality preserves the offscreen fog comparison");
    Expect(v.rt_debug_pair_near_fog_layers, "quality preserves the nearby fog layer comparison");
    Expect(v.rt_debug_parallel_fog_filter, "quality preserves the parallel fog filter comparison");
    Expect(!v.rt_debug_gpu_fog_counters, "quality preserves the GPU-local fog counters comparison");
    Expect(!v.rt_debug_gpu_scene_light, "quality preserves the GPU-local scene-light comparison");
    Expect(v.rt_debug_manual_static_foliage, "quality preserves manual static foliage classification");
    Expect(v.rt_debug_combined_lamp_core, "quality preserves the combined lamp shadow comparison");
    Save();
    {
        std::ifstream file(path);
        const std::string ini{std::istreambuf_iterator<char>(file), {}};
        Expect(ini.find("stable_reflections") == std::string::npos,
               "rough reflection stabilization is session-only");
        Expect(ini.find("local_fog_flow") == std::string::npos,
               "smaller fog physics area is session-only");
        Expect(ini.find("slow_offscreen_fog_light") == std::string::npos,
               "slower offscreen fog lighting is session-only");
        Expect(ini.find("pair_near_fog_layers") == std::string::npos,
               "fewer nearby fog layers is session-only");
        Expect(ini.find("parallel_fog_filter") == std::string::npos,
               "parallel fog filter is session-only");
        Expect(ini.find("gpu_fog_counters") == std::string::npos,
               "GPU-local fog counters are session-only");
        Expect(ini.find("gpu_scene_light") == std::string::npos,
               "GPU-local scene-light counters are session-only");
        Expect(ini.find("manual_static_foliage") == std::string::npos,
               "static foliage classification is session-only");
        Expect(ini.find("combined_lamp_core") == std::string::npos,
               "combined lamp shadow checks are session-only");
        Expect(ini.find("light_sampling") == std::string::npos, "light sampling is session-only");
        Expect(ini.find("restir_sky_gain") == std::string::npos, "ReSTIR skylight is session-only");
        for (const char* key : {"rt_debug_indirect_strength", "rt_debug_bounce_brightness",
                                "rt_debug_bounce_colour", "rt_debug_sky_bounce",
                                "rt_debug_sun_bounce", "rt_debug_lamp_bounce"}) {
            Expect(ini.find(key) == std::string::npos, "indirect lighting is session-only");
        }
    }
#endif

    // An explicit filter choice survives reload. A different profile starts with a fresh status.
    std::ofstream(path) << "rt_path_denoiser=0\nupscaler=dlss\n";
    Load();
    Expect(v.rt_path_denoiser == 0, "explicit built-in denoising with DLSS");
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::Standard &&
               v.rt_active_light_sampling == LightSampling::Standard,
           "a new session clears light sampling selection and status");
    Expect(!v.rt_debug_stable_reflections, "a new session resets rough reflection stabilization");
    Expect(!v.rt_debug_local_fog_flow, "a new session resets the fog physics area");
    Expect(!v.rt_debug_slow_offscreen_fog_light, "a new session resets offscreen fog lighting");
    Expect(!v.rt_debug_pair_near_fog_layers, "a new session resets the nearby fog layer comparison");
    Expect(!v.rt_debug_parallel_fog_filter, "a new session resets the parallel fog filter");
    Expect(v.rt_debug_gpu_fog_counters, "a new session enables GPU-local fog counters again");
    Expect(v.rt_debug_gpu_scene_light, "a new session enables GPU-local scene-light counters again");
    Expect(!v.rt_debug_manual_static_foliage, "a new session restores automatic static foliage");
    Expect(!v.rt_debug_combined_lamp_core, "a new session disables combined lamp shadow checks");
    Expect(v.rt_restir_sky_gain == 1.0f, "a new session resets ReSTIR skylight to 1x");
    Expect(indirect_is_neutral(v), "a new session resets indirect lighting");
#endif
    Save();
    v.rt_path_denoiser = 1;
    Load();
    Expect(v.rt_path_denoiser == 0, "built-in selection saved");
    v.rt_active_denoiser = ActiveDenoiser::BuiltIn;
    v.rt_rr_problem = "Unavailable";
    v.rt_nrd_problem = "Unavailable";
    std::ofstream(path) << "upscaler=dlss\nrt_half_bounce=0\n";
    Load();
    Expect(v.rt_path_denoiser == 1 && v.rt_active_denoiser == ActiveDenoiser::Inactive &&
               !v.rt_rr_problem.load() && !v.rt_nrd_problem.load(),
           "no stale selection or fallback on a fresh profile");
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::Probabilistic && !v.rt_half_bounce,
           "RR sampling default preserves explicit full-rate configuration");
#endif
    Environment("BB_RT_PATH_DENOISER", "0");
    Load();
    Expect(v.rt_path_denoiser == 0, "denoiser environment override");
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::Standard,
           "sampling default follows the denoiser environment override");
#endif
    Environment("BB_RT_PATH_DENOISER", nullptr);

    std::ofstream(path) << "rt_path_denoiser=2\n";
    Load();
#ifdef BB_NRD
    Expect(v.rt_path_denoiser == 2, "optional NRD selection");
#ifndef BB_PT_PUBLIC
    Expect(v.rt_light_sampling == LightSampling::Standard &&
               v.rt_active_light_sampling == LightSampling::Standard,
           "NRD starts with Standard sampling");
#endif
    Expect(!v.rt_debug_nrd_detail && !v.rt_debug_nrd_narrow, "NRD comparisons default off");
    v.rt_debug_nrd_detail = v.rt_debug_nrd_narrow = true;
    Save();
    {
        std::ifstream file(path);
        const std::string ini{std::istreambuf_iterator<char>(file), {}};
        Expect(ini.find("rt_debug_nrd") == std::string::npos, "NRD comparisons are session-only");
    }
    v.rt_debug_nrd_detail = v.rt_debug_nrd_narrow = false;
    v.rt_path_denoiser = 1;
    Load();
    Expect(v.rt_path_denoiser == 2, "NRD selection saved");
    constexpr int expected_nrd = 2;
#else
    Expect(v.rt_path_denoiser == 1, "public builds retain the existing denoiser range");
    constexpr int expected_nrd = 1;
#endif
    std::ofstream(path) << "rt_path_denoiser=0\n";
    Environment("BB_RT_PATH_DENOISER", "2");
    Load();
    Expect(v.rt_path_denoiser == expected_nrd, "NRD environment override follows build support");
    Environment("BB_RT_PATH_DENOISER", nullptr);
    std::ofstream(path) << "rt_path_denoiser=3\n";
    Load();
    Expect(v.rt_path_denoiser == 1, "an unknown value retains legacy clamping");

#ifndef BB_PT_PUBLIC
    // Creative choices survive quality changes without turning an old file into Custom.
    std::ofstream(path) << "post_style=realism\npost_tone=filmic\npost_strength_realism=73\n"
                          "post_strength_gothic=32\npost_strength_cinematic=101\n"
                          "post_strength_moonlit=-1\npost_compare=1\npost_sharpness=35\n";
    Load();
    Check(High, high);
    Expect(v.post.style == 1 && v.post.tone == 3 && !v.post.compare &&
               v.post.strength[1] == 73 && v.post.strength[2] == 32 &&
               v.post.strength[3] == 100 && v.post.strength[4] == 0,
           "post-processing settings and bounds");
    Expect(!SceneGrade(v, true).Active(), "stock lighting stays ungraded");
    v.rt_path = v.rt_shadows = true;
    const auto grade = SceneGrade(v, true);
    v.upscaler = UpscalerDlss;
    v.sharpen = true;
    Expect(PostSharpness(v, true) == 0.0f, "never apply a second sharpening stage");
    v.sharpen = false;
    Expect(PostSharpness(v, true) == 0.35f && PostSharpness(v, false) == 0.0f,
           "only sharpen traced backgrounds before the HUD");
    Expect(!SceneGrade(v, false).Active() && grade.grade[0] == 0.73f &&
               grade.grade[1] == 1.04f && grade.grade[2] == 0.32f &&
               grade.grade[3] == 0.96f, "tone overrides only the curve on traced frames");
    // The comparison changes just the curve, only with Realism's own tone response.
    Expect(!v.post.strong_realism, "stronger Realism defaults off");
    v.post.strong_realism = true;
    Expect(SceneGrade(v, true).flags == 0, "explicit tone overrides the comparison");
    v.post.tone = 0;
    Expect(SceneGrade(v, true).flags == PostGrade::StrongRealism, "Realism contrast comparison");
    v.post.split = true;
    Expect(SceneGrade(v, true).flags == (PostGrade::Split | PostGrade::StrongRealism),
           "Realism and split comparisons work together");
    v.post.compare = true;
    Expect(SceneGrade(v, true).flags == 0 && !SceneGrade(v, true).Active(),
           "Hold for Original bypasses both comparisons");
    v.post.compare = false;
    v.post.style = 2;
    Expect(SceneGrade(v, true).flags == PostGrade::Split, "other presets retain their own curves");
    v.post.tone = 3;
    v.rt_path_view = 2;
    Expect(!SceneGrade(v, true).Active() && PostSharpness(v, true) == 0.0f,
           "diagnostic views bypass grading and late sharpening");
    v.rt_path_view = 0;
    v.post.style = 4;
    Expect(!SceneGrade(v, true).Active(), "zero strength skips grading");
    v.post.style = 2;
    SelectPtQuality(Low);
    v.post.compare = true;
    Expect(!SceneGrade(v, true).Active() && PostSharpness(v, true) == 0.35f,
           "comparison restores original colours without changing sharpening");
    Save();
    v.post.style = 0;
    Load();
    Check(Low, low);
    Expect(!v.post.strong_realism && !v.post.split, "preview flags never persist");
    Expect(v.post.style == 2 && v.post.tone == 3 && !v.post.compare && v.post.sharpness == 35 &&
               v.post.strength[1] == 73 && SceneGrade(v, true).grade[0] == 0.32f,
           "comparison never persists and every style keeps its strength");
    std::ofstream(path) << "post_style=unknown\npost_tone=99\npost_strength_realism=20bad\n";
    Load();
    Expect(!SceneGrade(v, true).Active() && !v.post.style && !v.post.tone &&
               v.post.strength[1] == 100 && v.post.sharpness == 0,
           "invalid grade falls back to Original and missing sharpness resets to zero");
#endif

    // A legacy INI keeps its prior settings. Named profiles change only the quality fields.
    std::ofstream(path) << "rt_path=1\nrt_shadows=1\nrt_water=0\nrt_reflect=0\n"
                          "rt_path_denoiser=1\nupscaler=dlss\npreset=2\n"
                          "rt_bounce_count=3\nrt_reflect_rays=6\nrt_reflect_bounces=3\n"
                          "rt_half_bounce=0\nrt_close_bounces=0\nrt_lamp_rays=0\n"
                          "rt_fog=0\nrt_reactive_mist=1\nrt_fog_physics=0\n"
                          "rt_foliage=0\nrt_leaf_light=1\nrt_foliage_solid=1\n"
                          "rt_keep_game_fog=1\nrt_fog_game=0.25\nrt_fog_far_density=0.05\n"
                          "rt_fog_level_density=0.50\nrt_gi_eye=0\nrt_eye_bias=0.25\n"
                          "rt_glare=0\nrt_keep_placed_lights=1\n"
                          "rt_eye_histogram=0\nrt_debug_classic_exposure=1\n";
    const Profile legacy = {3, 6, 3, 0, 0, 0, 0, 1, 0, 1, 0, 4, 0, 1, 1};
    Load();
    Check(Custom, legacy);
    SelectPtQuality(Ultra);
    Check(Ultra, ultra);
    Expect(v.rt_path && v.rt_shadows && !v.rt_reflect && !v.rt_water,
           "master switches through preset change");
    Expect(v.rt_path_denoiser == 1 && v.upscaler == UpscalerDlss && v.preset == Balanced,
           "denoiser and scaling through preset change");
    Expect(v.startup_rr_priority && RrPriority(), "DLSS PT uses live resolution for RR");
    v.output_res = 4;
    Expect(!RrPriority(), "ultrawide keeps the fixed camera and HUD patch");
    v.output_res = v.startup_output_res;
    Environment("BB_RENDER_RES", "1706x960");
    Environment("BB_AUTO_RENDER_RES", nullptr);
    Expect(!RrPriority(), "manual resolution override");
    Environment("BB_AUTO_RENDER_RES", "1");
    Expect(RrPriority() && ResolutionNeedsRestart(), "fixed to live for RR at restart");
    Environment("BB_RENDER_RES", nullptr);
    Environment("BB_AUTO_RENDER_RES", nullptr);
    Save();
    Load();
    Check(Ultra, ultra);
    Expect(!v.rt_water, "saved water preference survives a named preset reload");
    Expect(v.rt_keep_game_fog && !v.rt_gi_eye && v.rt_eye_bias == 0.25f && !v.rt_glare &&
               v.rt_keep_placed_lights,
           "saved lighting and exposure preferences survive a named preset reload");
    const auto baseline = DefaultFogLook();
    Expect(baseline[FogLook::GameFog] == 0.25f && baseline[FogLook::FarDensity] == 0.05f &&
               baseline[FogLook::LevelDensity] == 0.50f,
           "saved fog look survives a named preset reload");
    auto frame_look = baseline;
    ApplyGameFogOverride(frame_look, false);
    Expect(frame_look == baseline, "disabled override preserves resolved fog");
    ApplyGameFogOverride(frame_look, v.rt_keep_game_fog);
    auto expected = baseline;
    expected[FogLook::GameFog] = 1.0f;
    expected[FogLook::FarDensity] = 0.0f;
    Expect(frame_look == expected && DefaultFogLook() == baseline,
           "game fog override affects only the two frame values");
    SelectPtQuality(Custom);
    Check(Custom, legacy);
    v.rt_reflect_rays = 5;
    v.rt_extra_indirect = false;
    v.rt_extra_rough = true;
    v.rt_fog_quality = 1;
    v.rt_foliage = true;
    v.rt_leaf_light = false;
    Save();

    auto launcher_select = [&](const char* name) {
        std::ifstream in(path);
        std::string ini{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        in.close();
        const auto start = ini.find("rt_quality=");
        Expect(start != std::string::npos, "saved selector");
        Expect(ini.find("rt_eye_histogram=") == std::string::npos &&
                   ini.find("rt_debug_classic_exposure=") == std::string::npos,
               "obsolete exposure keys are omitted");
        ini.replace(start, ini.find('\n', start) - start, std::string("rt_quality=") + name);
        std::ofstream(path) << ini;
    };
    launcher_select("med");
    Environment("BB_RT_BOUNCES", "3");
    Environment("BB_RT_EXTRA_INDIRECT", "1");
    Environment("BB_RT_EXTRA_ROUGH", "1");
    Environment("BB_RT_HIGH_RES_FOG", "1");
    Load();
    auto overridden = medium;
    overridden[0] = 3;
    overridden[9] = overridden[10] = 1;
    overridden[11] = 4;
    Check(Med, overridden);
    Environment("BB_RT_BOUNCES", nullptr);
    Environment("BB_RT_EXTRA_INDIRECT", nullptr);
    Environment("BB_RT_EXTRA_ROUGH", nullptr);
    Environment("BB_RT_HIGH_RES_FOG", nullptr);
    Save();
    launcher_select("custom");
    Load();
    auto edited = legacy;
    edited[1] = 5;
    edited[9] = 0;
    edited[10] = 1;
    edited[11] = 1;
    edited[12] = 1;
    edited[13] = 0;
    Check(Custom, edited);
    SelectPtQuality(High);
    Check(High, high);
    SelectPtQuality(Custom);
    Check(Custom, edited);
    launcher_select("unknown");
    Load();
    Check(Custom, edited);

    // Foliage alone is enough to establish a saved Custom profile.
    std::ofstream(path) << "rt_quality=high\nrt_foliage=0\nrt_leaf_light=0\nrt_foliage_solid=1\n";
    Load();
    Check(High, high);
    SelectPtQuality(Custom);
    Expect(!v.rt_foliage && !v.rt_leaf_light && v.rt_foliage_solid,
           "restore foliage-only Custom values while using a named preset");
    Expect(!v.rt_keep_game_fog, "game fog override defaults off");

    // Keep each old numeric mode when moving between presets and saving.
    for (int level = 0; level < FogQualityCount; ++level) {
        std::ofstream(path) << "rt_fog_quality=" << level << "\n";
        Load();
        Expect(v.rt_quality == Custom && v.rt_fog_quality == level, "legacy numeric fog level");
        SelectPtQuality(Ultra);
        Save();
        std::ifstream in(path);
        const std::string ini{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        Expect(ini.find("rt_high_res_fog=") == std::string::npos, "write only the fog level");
        in.close();
        Load();
        Check(Ultra, ultra);
        SelectPtQuality(Custom);
        Expect(v.rt_fog_quality == level, "restore saved Custom fog level");
    }

    // A water toggle must not change fog, even when a named preset is saved in between.
    std::ofstream(path) << "rt_quality=custom\nrt_fog=1\nrt_fog_quality=3\nrt_water=1\n";
    Load();
    for (bool water : {false, true}) {
        v.rt_water = water;
        SelectPtQuality(Low);
        Save();
        v.rt_water = !water;
        Load();
        Expect(v.rt_water == water && !v.rt_fog, "restore water with Low fog disabled");
        SelectPtQuality(Custom);
        Expect(v.rt_water == water && v.rt_fog && v.rt_fog_quality == 3,
               "restore water and Very fine fog independently");
    }

#ifndef BB_PT_PUBLIC
    Expect(!Values{}.rt_water_full_color, "full-precision water color defaults off");
    std::ofstream(path) << "rt_quality=custom\nrt_water=0\nrt_reflect=1\nrt_fog=1\n";
    Load();
    v.rt_water_full_color = true;
    Expect(!v.rt_water && v.rt_reflect && v.rt_fog,
           "water color comparison leaves water, reflections and fog alone");
    Save();
    {
        std::ifstream in(path);
        const std::string ini{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        Expect(ini.find("rt_water_full_color") == std::string::npos,
               "water color comparison is not saved");
    }
    Load();
    Expect(v.rt_water_full_color, "reloading settings keeps the live water color comparison");
    v.rt_water_full_color = false;
    Expect(!v.rt_water && v.rt_reflect && v.rt_fog,
           "water, reflections and fog preferences survive the comparison");
#endif

    auto check_fog = [&](const char* ini, int level, const char* check) {
        std::ofstream(path) << ini;
        Load();
        Expect(v.rt_fog_quality == level, check);
    };
    check_fog("rt_high_res_fog=0\n", 2, "legacy checkbox off");
    check_fog("rt_high_res_fog=1\n", 4, "legacy checkbox on");
    check_fog("rt_fog_quality=3\nrt_high_res_fog=0\n", 3, "explicit fog level before checkbox");
    check_fog("rt_high_res_fog=1\nrt_fog_quality=1\n", 1, "explicit fog level after checkbox");
    check_fog("rt_fog_quality=-2\n", 0, "clamp negative fog level");
    check_fog("rt_fog_quality=9\n", 4, "clamp high fog level");

    Environment("BB_RT_HIGH_RES_FOG", "0");
    check_fog("rt_quality=ultra\n", 2, "legacy fog environment override off");
    Environment("BB_RT_FOG_QUALITY", "3");
    check_fog("rt_fog_quality=1\n", 3, "explicit fog environment override");
    Environment("BB_RT_FOG_QUALITY", "9");
    check_fog("rt_fog_quality=1\n", 4, "clamp fog environment override");
    Environment("BB_RT_FOG_QUALITY", nullptr);
    Environment("BB_RT_HIGH_RES_FOG", nullptr);

    Expect(!Values{}.rt_precise_ray_origins, "precise ray origins default off");
    Expect(!Values{}.rt_precise_reflection_origins, "precise reflection origins default off");
    std::ofstream(path) << "rt_precise_ray_origins=1\n";
    Load();
    Check(High, high);
    Expect(v.rt_precise_ray_origins && !v.rt_precise_reflection_origins,
           "load diffuse preference independently without changing default quality");
    std::ofstream(path) << "rt_precise_reflection_origins=1\n";
    Load();
    Check(High, high);
    Expect(!v.rt_precise_ray_origins && v.rt_precise_reflection_origins,
           "load reflection preference independently without changing default quality");

    for (const bool precise_diffuse : {false, true}) {
        for (const bool precise_reflection : {false, true}) {
            v.rt_precise_ray_origins = precise_diffuse;
            v.rt_precise_reflection_origins = precise_reflection;
            for (const PtQuality quality : {Low, Med, High, Ultra, Custom}) {
                SelectPtQuality(quality);
                Expect(v.rt_precise_ray_origins == precise_diffuse &&
                           v.rt_precise_reflection_origins == precise_reflection,
                       "presets preserve both ray origin preferences independently");
            }
            SelectPtQuality(Ultra);
            Save();
            v.rt_precise_ray_origins = !precise_diffuse;
            v.rt_precise_reflection_origins = !precise_reflection;
            Load();
            Check(Ultra, ultra);
            Expect(v.rt_precise_ray_origins == precise_diffuse &&
                       v.rt_precise_reflection_origins == precise_reflection,
                   "restore both saved ray origin preferences");
        }
    }
    std::ofstream(path) << "rt_quality=low\nrt_reflect=0\n";
    Load();
    Check(Low, low);
    Expect(!v.rt_reflect && !v.rt_precise_ray_origins && !v.rt_precise_reflection_origins,
           "older configurations retain reflections off and load missing preferences as off");
}
