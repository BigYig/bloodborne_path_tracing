// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the actual overlay widgets with Dear ImGui's navigation activation.
// Including the implementation keeps internal menu helpers out of the public API.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include "imgui_internal.h"
#include "../gpu/shim/bbport_overlay.cpp"
#include <windows.h>

static int restarts = 0;
// Keep the restart observable while linking the renderer's actual runtime dependencies.
extern "C" void overlay_test_restart() { ++restarts; }
// The PC System menu lives in another translation unit and keeps the real name.
extern "C" void runtime_restart() { overlay_test_restart(); }

static std::string Frame(ImGuiID activate = 0, ImGuiWindow* target = nullptr) {
    ImGui::GetIO().DeltaTime = 1.0f / 60;
    ImGui::NewFrame();
    auto& g = *ImGui::GetCurrentContext();
    if (activate) {
        g.NavWindow = target;
        g.NavInputSource = ImGuiInputSource_Keyboard;
        g.NavActivateId = g.NavActivateDownId = g.NavActivatePressedId = activate;
        g.NavActivateFlags = ImGuiActivateFlags_None;
    }
    ImGui::LogToBuffer();
    BbOverlay::Menu();
#ifndef BB_PT_PUBLIC
    BbOverlay::FogEdit::Finish();
#endif
    const std::string text = g.LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::Render();
    return text;
}

int main() {
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    wchar_t temporary[MAX_PATH]{};
    assert(GetTempFileNameW(std::filesystem::temp_directory_path().c_str(), L"bbo", 0, temporary));
    const auto path = std::filesystem::path(temporary).string();
    _putenv_s("BB_CONFIG", path.c_str());
    _putenv_s("BB_SHARED_GRAPHICS_CONFIG", "1");
    _putenv_s("BB_RENDER_RES", "");
    _putenv_s("BB_LIVE_RES", "");
    std::ofstream(path) << "upscaler=fsr411\nobject_motion=1\nfsr411_backend=vk\n"
                          "object_motion_cache=0\nfsr_compatibility_options=1\n"
                          "live_resolution=0\neffect_dof=1\n"
                          "rt_quality=custom\nrt_bounce_count=1\nrt_reflect_rays=1\n"
                          "rt_fog=0\nrt_fog_quality=2\nrt_extra_indirect=0\nrt_extra_rough=0\n"
                          "rt_fog_physics_area=21\n"
                          "rt_water=1\nrt_keep_game_fog=0\nrt_fog_physics=0\n"
                          "rt_foliage=0\nrt_leaf_light=0\nrt_foliage_solid=0\n";
    BbSettings::Load();
    auto& s = BbSettings::Get();
    assert(!s.rt_pick_tint);
    assert(s.rt_fog_physics_area == 21);
    assert(!s.rt_stable_reflections);
    assert(s.rt_path_denoiser == 1);
    s.fsr411_supported = s.fsr4_supported = true;
    for (auto& version : s.fsr41_backend_supported)
        for (auto& supported : version) supported = true;
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {3840, 2160};
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    assert(pixels && width > 0 && height > 0);
    BbOverlay::SetOpen(true);
    Frame();
    auto text = Frame();
    assert(text.find("FSR 4.1 Settings") != std::string::npos);
    assert(text.find("Selected: FSR 4.1.1 - Vulkan (fsr4vk)") != std::string::npos);
    assert(text.find("Advanced FSR options") == std::string::npos);
    assert(text.find("FSR 4.1 backend") == std::string::npos);
    ImGuiWindow* settings_window = ImGui::FindWindowByName("###settings");
    assert(settings_window);
    ImGuiWindow* window = settings_window;
    const ImGuiID tab_bar_id = settings_window->GetID("Settings tabs");
    auto* tab_bar = ImGui::GetCurrentContext()->TabBars.GetByKey(tab_bar_id);
    assert(tab_bar);
    constexpr const char* tabs[] = {"Graphics", "Path tracing", "Volumetric fog", "Post-processing",
#ifndef BB_PT_PUBLIC
                                     "World Editor", "Debug",
#endif
    };
    assert(tab_bar->Tabs.Size == IM_ARRAYSIZE(tabs));
    for (int i = 0; i < IM_ARRAYSIZE(tabs); ++i) {
        assert(tab_bar->Tabs[i].ID == ImHashStr(tabs[i], 0, tab_bar_id));
    }
    // Exercise the tabs through ImGui's navigation, then target the selected scroll region.
    const auto tab = [&](const char* name) {
        const auto id = ImHashStr(name, 0, tab_bar_id);
        Frame(id, settings_window);
        const auto contents = Frame();
        const auto prefix = std::string(settings_window->Name) + "/" + name + "_";
        const auto& windows = ImGui::GetCurrentContext()->Windows;
        const auto child = std::find_if(windows.begin(), windows.end(), [&](ImGuiWindow* w) {
            return w->Active && std::string(w->Name).starts_with(prefix);
        });
        assert(child != windows.end());
        window = *child;
        return contents;
    };
    tab("Graphics");
    // Credits should be readable without enabling PT or a particular upscaler.
    const auto credits_id = window->GetID("Credits and licenses");
    Frame(credits_id, window);
    const auto credits = Frame();
    for (const char* credit : {"Supermedo", "IFreemz", "NVIDIA DLSS SDK", "Ray Reconstruction",
                               "trademarks of NVIDIA Corporation"}) {
        assert(credits.find(credit) != std::string::npos);
    }
    Frame(credits_id, window);
    // The public menu must expose the same presets without any editor controls.
    s.rt_supported = true;
    s.startup_rt_shadows = true;
    s.rt_path = true;
    s.rt_shadows = true;
    const int scale = s.preset;
    const int upscaler = s.upscaler;
    const auto choose_combo = [&](const char* label, const char* name, int index = -1) {
        Frame(window->GetID(label), window);
        Frame();
        auto& stack = ImGui::GetCurrentContext()->OpenPopupStack;
        assert(!stack.empty() && stack.back().Window);
        auto* choices = stack.back().Window;
        const auto id = index < 0 ? choices->GetID(name) : ImHashStr(name, 0, choices->GetID(index));
        Frame(id, choices);
        return Frame();
    };
    const auto choose_quality = [&](const char* name) { return choose_combo("PT Quality", name); };
    constexpr const char* extra_indirect = "Extra indirect light samples##pt";
    constexpr const char* extra_rough = "Extra rough reflection samples##pt";
    constexpr const char* fog_quality = "Fog quality##pt";
    constexpr const char* pt_water = "PT Water##pt";
    constexpr const char* smooth_fog = "Smooth fog at surfaces";
    constexpr const char* smooth_fog_rows = "Smooth fog between rows";
    constexpr const char* water_tint_fade = "Use original water tint fade";
    constexpr const char* stabilize = "Stabilize rough reflections";
    constexpr const char* light_sampling = "Light sampling";
    constexpr const char* sharp_priority = "Prioritize sharp reflections";
    constexpr const char* expanded_probabilistic = "Probabilistic metals and wet ground";
    constexpr const char* later_lobes = "Probabilistic later bounces";
    constexpr const char* bounce_roulette = "End weak paths early";
    constexpr const char* share_cell_ray = "Reuse mixed-cell reflection rays";
    constexpr const char* leaf_direct = "Sample one foliage side";
    constexpr const char* direct_materials = "Direct material evaluation";
    constexpr const char* direct_reflect = "Direct materials for regular reflections";
    constexpr const char* direct_sharp = "Direct materials for sharp reflections";
    constexpr const char* rough_estimate = "Estimate color for rough reflections";
    constexpr const char* lean_fog = "Reduce fog probe overhead";
    constexpr const char* reflection_pipeline = "Reflection tracing pipeline";
    constexpr const char* main_pipeline = "Half-rate main tracing pipeline";
    constexpr const char* full_rate_raygen = "Full-rate ray generation";
    constexpr const char* lamp_grid = "Spatial lamp grid";
    constexpr const char* indirect_lamp_candidates = "Indirect lamp candidates";
#ifndef BB_PT_PUBLIC
    constexpr const char* experimental_sampling = "Experimental light sampling";
#endif
    const auto check_sample_controls = [](const std::string& frame, bool visible) {
        assert(frame.find("High-resolution fog") == std::string::npos);
        for (const char* label : {"Extra indirect light samples", "Extra rough reflection samples",
                                  "PT Water"}) {
            assert((frame.find(label) != std::string::npos) == visible);
        }
    };
    constexpr const char* keep_game_fog = "Keep game's own fog##pt";
    constexpr const char* player_light = "Disable player light##pt";
    constexpr const char* fill_lights = "Disable fill lights##pt";
    constexpr const char* foliage = "RT foliage";
    constexpr const char* foliage_classification = "Foliage classification";
    constexpr const char* leaf_light = "Light through leaves##pt";
    constexpr const char* solid_leaves = "Solid leaves for bounced light##pt";
    constexpr const char* eye = "Eye adaptation##pt";
    constexpr const char* local_exposure = "Depth-aware local exposure";
    constexpr const char* glare = "Glare##pt";
    const auto check_exposure_controls = [](const std::string& frame, bool visible) {
        for (const char* label : {"Eye adaptation", "Exposure compensation", "Shadow recovery",
                                  "Highlight transition", "Depth-aware local exposure",
                                  "Local exposure strength", "Brightens up to", "Dims down to", "Glare"}) {
            assert((frame.find(label) != std::string::npos) == visible);
        }
    };
    const auto check_moved_controls = [&](const std::string& frame, bool visible) {
        for (const char* label : {"Disable player light", "RT foliage", "Light through leaves",
                                  "Solid leaves for bounced light", foliage_classification}) {
            assert((frame.find(label) != std::string::npos) == visible);
        }
        check_exposure_controls(frame, false);
        assert(frame.find("Exposure meter") == std::string::npos);
        assert(frame.find("Compare classic exposure") == std::string::npos);
        assert(frame.find(smooth_fog) == std::string::npos);
        assert(frame.find(smooth_fog_rows) == std::string::npos);
        assert(frame.find(water_tint_fade) == std::string::npos);
    };
    const auto activate = [&](const char* label) { Frame(window->GetID(label), window); };
    constexpr const char* reflections = "RT reflections";
    const auto check_reflection_controls = [&](const std::string& frame, bool checkboxes,
                                               bool sliders) {
        for (const char* label : {reflections, "Metal reflections", "Sharp metal highlights",
                                  "Light through glass", "See-through glass", "Glass refraction",
                                  "Full-res mirror reflections"}) {
            const bool found = frame.find(std::string("[x] ") + label) != std::string::npos ||
                               frame.find(std::string("[ ] ") + label) != std::string::npos;
            assert(found == checkboxes);
        }
        for (const char* label : {"Reflection strength", "Glass reflections", "Glass grime"}) {
            assert((frame.find(label) != std::string::npos) == sliders);
        }
    };
    const auto check_disabled_combo = [&](const char* label) {
        activate(label);
        assert(ImGui::GetCurrentContext()->OpenPopupStack.empty());
    };
#ifndef BB_PT_PUBLIC
    const auto choose_experiment = [&](const char* mode) {
        tab("Debug");
        choose_combo(experimental_sampling, mode);
        tab("Path tracing");
    };
    const auto sampling_has_skylight = [&] {
        const auto debug = tab("Debug");
        tab("Path tracing");
        return debug.find("ReSTIR skylight") != std::string::npos;
    };
#endif
    tab("Path tracing");
    text = choose_quality("Low");
    assert(s.rt_quality == BbSettings::PtQuality::Low && !s.rt_fog);
    check_reflection_controls(text, true, false);
    // The preference is available with FSR and independent of the PT sampling preset.
    using BbSettings::ActiveDenoiser;
    assert(text.find("Denoiser inactive") != std::string::npos);
    assert(text.find("Active denoiser:") == std::string::npos);
    using BbSettings::LightSampling;
    assert(text.find(light_sampling) != std::string::npos);
#ifndef BB_PT_PUBLIC
    assert(!sampling_has_skylight());
#endif
    // The RR preference is independent of whether the current frame can use it.
    assert(s.rt_light_sampling == LightSampling::Probabilistic);
    assert(s.rt_active_light_sampling == LightSampling::Standard);
    assert(text.find("Light sampling inactive") != std::string::npos);
    assert(text.find(sharp_priority) != std::string::npos && !s.rt_prioritize_sharp_reflections);
    activate(sharp_priority);
    assert(s.rt_prioritize_sharp_reflections);
    s.rt_active_denoiser = ActiveDenoiser::BuiltIn;
    s.rt_rr_problem = "Choose DLSS as the upscaler to use Ray Reconstruction.";
    text = Frame();
    assert(text.find("Active denoiser: Built-in") != std::string::npos);
    assert(text.find("Choose DLSS as the upscaler") != std::string::npos);
    text = choose_combo("Denoiser", "Built-in");
    assert(s.rt_path_denoiser == 0 && s.rt_quality == BbSettings::PtQuality::Low);
    assert(text.find("Choose DLSS as the upscaler") == std::string::npos);
    assert(text.find("Built-in denoising always uses Standard sampling.") != std::string::npos);
    assert(text.find("Select DLSS Ray Reconstruction to use Probabilistic") != std::string::npos);
    assert(text.find(sharp_priority) != std::string::npos);
    activate(sharp_priority);
    assert(s.rt_prioritize_sharp_reflections);
    choose_combo("Denoiser", "DLSS Ray Reconstruction");
    assert(s.rt_path_denoiser == 1 && s.rt_quality == BbSettings::PtQuality::Low);
    s.upscaler = BbSettings::UpscalerDlss;
    s.rt_rr_problem = nullptr;
    s.rt_active_denoiser = ActiveDenoiser::RayReconstruction;
    text = Frame();
    assert(text.find("Active denoiser: DLSS Ray Reconstruction") != std::string::npos);
    assert(text.find("Active denoiser: Built-in") == std::string::npos);
    assert(s.rt_light_sampling == LightSampling::Probabilistic);
    s.rt_active_light_sampling = LightSampling::Probabilistic;
    assert(Frame().find("Active light sampling: Probabilistic") != std::string::npos);
    text = choose_combo(light_sampling, "Standard");
    assert(s.rt_light_sampling == LightSampling::Standard);
    assert(text.find(sharp_priority) == std::string::npos);
    activate(reflections);
    assert(!s.rt_reflect);
    assert(Frame().find("Enable reflections to use Probabilistic") != std::string::npos);
    activate(light_sampling);
    text = Frame();
    assert(text.find("Probabilistic") != std::string::npos);
    for (const char* label : {"Adaptive", "R2", "ReSTIR GI", "ReSTIR skylight"}) {
        assert(text.find(label) == std::string::npos);
    }
    auto& sampling_stack = ImGui::GetCurrentContext()->OpenPopupStack;
    assert(!sampling_stack.empty() && sampling_stack.back().Window);
    auto* sampling_choices = sampling_stack.back().Window;
    Frame(sampling_choices->GetID("Probabilistic"), sampling_choices);
    assert(s.rt_light_sampling == LightSampling::Standard && !sampling_stack.empty());
    Frame(sampling_choices->GetID("Standard"), sampling_choices);
    assert(sampling_stack.empty());
    activate(reflections);
    assert(s.rt_reflect);
    text = choose_combo(light_sampling, "Probabilistic");
    assert(s.rt_light_sampling == LightSampling::Probabilistic);
    assert(text.find(sharp_priority) != std::string::npos);
    activate(reflections);
    assert(!s.rt_reflect && Frame().find(sharp_priority) != std::string::npos);
    activate(sharp_priority);
    assert(s.rt_prioritize_sharp_reflections);
    activate(reflections);
    assert(s.rt_reflect && s.rt_prioritize_sharp_reflections);
#ifndef BB_PT_PUBLIC
    choose_experiment("R2");
    assert(Frame().find(sharp_priority) == std::string::npos);
    assert(s.rt_light_sampling == LightSampling::R2 && s.rt_path_denoiser == 1);
    s.rt_active_light_sampling = LightSampling::R2;
    assert(Frame().find("Active light sampling: R2") != std::string::npos);
    choose_experiment("Adaptive");
    text = Frame();
    assert(text.find("Active light sampling: R2") != std::string::npos);
    assert(text.find("warming up or unavailable") != std::string::npos);
    s.rt_active_light_sampling = LightSampling::Adaptive;
    text = Frame();
    assert(text.find("Active light sampling: Adaptive") != std::string::npos);
    assert(s.rt_light_sampling == LightSampling::Adaptive && s.rt_path_denoiser == 1);
    assert(s.rt_quality == BbSettings::PtQuality::Low && s.upscaler == BbSettings::UpscalerDlss);
    assert(!sampling_has_skylight());
    choose_experiment("ReSTIR GI");
    text = Frame();
    assert(s.rt_light_sampling == LightSampling::RestirGi && s.rt_path_denoiser == 1);
    assert(sampling_has_skylight());
    assert(text.find("Active light sampling: Adaptive") != std::string::npos);
    assert(text.find("warming up or unavailable") != std::string::npos);
    s.rt_active_light_sampling = LightSampling::RestirGi;
    assert(Frame().find("Active light sampling: ReSTIR GI") != std::string::npos);
    choose_experiment("Use Path tracing choice");
    assert(s.rt_light_sampling == LightSampling::Probabilistic);
    assert(Frame().find(sharp_priority) != std::string::npos && s.rt_prioritize_sharp_reflections);
    choose_experiment("ReSTIR GI");
#endif
    constexpr const char* dof_label = "Depth of field (DoF)";
    constexpr const char* live_label = "Live resolution changes";
    const auto* dof = std::find_if(std::begin(BbSettings::Effects), std::end(BbSettings::Effects),
                                  [](const auto& effect) {
                                      return std::strcmp(effect.key, "effect_dof") == 0;
                                  });
    assert(dof != std::end(BbSettings::Effects));
    auto& dof_saved = s.effects[dof - std::begin(BbSettings::Effects)];
    assert(text.find("Sharp UI") != std::string::npos);
    text = tab("Graphics");
    assert(text.find("Ray Reconstruction uses live resolution.") != std::string::npos);
    assert(text.find("[ ] Depth of field (DoF)") != std::string::npos);
    assert(text.find("Apply and restart") != std::string::npos);
    check_disabled_combo(live_label);
    activate(dof_label);
    assert(s.live_resolution == 0 && dof_saved);

    // The effective startup settings match even if a saved preference differs.
    s.startup_rr_priority = true;
    s.live_resolution = -1;
    text = Frame();
    assert(text.find("Apply and restart") == std::string::npos);
    tab("Path tracing");
#ifndef BB_PT_PUBLIC
    constexpr float test_restir_sky_gain = 2.0f;
    s.rt_restir_sky_gain = test_restir_sky_gain;
#endif
    text = choose_combo("Denoiser", "Built-in");
#ifndef BB_PT_PUBLIC
    assert(s.rt_light_sampling == LightSampling::RestirGi);
    assert(s.rt_restir_sky_gain == test_restir_sky_gain);
    assert(!sampling_has_skylight());
    assert(text.find("Built-in denoising always uses Standard sampling.") != std::string::npos);
#endif
    text = tab("Graphics");
    assert(text.find("Ray Reconstruction uses live resolution.") == std::string::npos);
    assert(text.find("[x] Depth of field (DoF)") != std::string::npos);
    assert(text.find("Apply and restart") != std::string::npos);
    assert(s.live_resolution == -1 && dof_saved);
    choose_combo(live_label, "Off (faster)");
    assert(s.live_resolution == 0);
    activate(dof_label);
    assert(!dof_saved);
    activate(dof_label);
    assert(dof_saved);
    tab("Path tracing");
    text = choose_combo("Denoiser", "DLSS Ray Reconstruction");
#ifndef BB_PT_PUBLIC
    assert(sampling_has_skylight());
    assert(s.rt_restir_sky_gain == test_restir_sky_gain);
    s.rt_restir_sky_gain = 1.0f;
    choose_experiment("Adaptive");
    text = Frame();
    assert(!sampling_has_skylight());
#endif
    BbOverlay::TogglePathTracing();
    text = tab("Graphics");
    assert(text.find("Ray Reconstruction uses live resolution.") == std::string::npos);
    assert(text.find("[x] Depth of field (DoF)") != std::string::npos);
    assert(text.find("Apply and restart") != std::string::npos);
    assert(s.live_resolution == 0 && dof_saved);
    BbOverlay::TogglePathTracing();
    assert(Frame().find("Apply and restart") == std::string::npos);
    s.startup_rr_priority = false;
    tab("Path tracing");

    s.rt_rr_problem = "Ray Reconstruction could not run for this frame.";
    s.rt_active_denoiser = ActiveDenoiser::Unfiltered;
    text = Frame();
    assert(text.find("Last path-traced frame was unfiltered.") != std::string::npos);
    assert(text.find("Ray Reconstruction could not run for this frame.") != std::string::npos);
    assert(text.find("Active denoiser:") == std::string::npos);
#ifndef BB_PT_PUBLIC
    assert(text.find("Active light sampling:") == std::string::npos);
#endif
    s.upscaler = upscaler;
    s.rt_rr_problem = nullptr;
    s.rt_active_denoiser = ActiveDenoiser::BuiltIn;

#ifdef BB_NRD
    s.rt_nrd_problem = "Half-rate bouncing is enabled.";
    text = choose_combo("Denoiser", "NVIDIA NRD-SH (diffuse)");
    assert(s.rt_path_denoiser == 2 && s.upscaler == upscaler);
    assert(text.find("Active denoiser: Built-in") != std::string::npos);
    assert(text.find("NRD-SH unavailable: Half-rate bouncing is enabled.") != std::string::npos);
    assert(text.find("Light sampling unavailable. Built-in fallback uses Standard.") != std::string::npos);
    assert(text.find("Active light sampling:") == std::string::npos);
    assert(s.rt_light_sampling == LightSampling::Adaptive);
    s.rt_active_denoiser = ActiveDenoiser::Nrd;
    s.rt_active_light_sampling = LightSampling::Standard;
    text = Frame();
    assert(text.find("Active denoiser: NVIDIA NRD-SH (diffuse)") != std::string::npos);
    assert(text.find("NRD-SH unavailable") == std::string::npos);
    assert(text.find("Active light sampling: Standard") != std::string::npos);
    assert(text.find("warming up or unavailable") != std::string::npos);
    s.rt_active_light_sampling = LightSampling::Adaptive;
    assert(Frame().find("Active light sampling: Adaptive") != std::string::npos);
    choose_experiment("ReSTIR GI");
    text = Frame();
    assert(s.rt_light_sampling == LightSampling::RestirGi && s.rt_path_denoiser == 2);
    assert(sampling_has_skylight());
    s.rt_active_light_sampling = LightSampling::RestirGi;
    assert(Frame().find("Active light sampling: ReSTIR GI") != std::string::npos);
    // A request alone must never claim that specular filtering ran.
    constexpr const char* nrd_reflections = "NRD opaque reflections (debug)";
    assert(text.find(nrd_reflections) != std::string::npos && !s.rt_debug_nrd_reflections);
    s.rt_nrd_problem = "No reflection guides.";
    activate(nrd_reflections);
    text = Frame();
    assert(s.rt_debug_nrd_reflections && s.rt_path_denoiser == 2 && s.upscaler == upscaler);
    assert(text.find("NRD reflections inactive: No reflection guides.") != std::string::npos);
    s.rt_nrd_problem = nullptr;
    s.rt_nrd_reflections_active = true;
    text = Frame();
    assert(text.find("Active denoiser: NVIDIA NRD-SH (diffuse + reflections)") != std::string::npos);
    assert(text.find("NRD reflections inactive") == std::string::npos);
    choose_experiment("R2");
    assert(s.rt_light_sampling == LightSampling::R2 && s.rt_debug_nrd_reflections &&
           s.rt_path_denoiser == 2 && s.upscaler == upscaler);
    activate(nrd_reflections);
    s.rt_nrd_reflections_active = false;
    assert(s.rt_light_sampling == LightSampling::R2 && !s.rt_debug_nrd_narrow && !s.rt_debug_nrd_detail);
    choose_experiment("Adaptive");
    assert(!s.rt_debug_nrd_reflections);
    constexpr const char* nrd_filter = "Narrow NRD prepass (debug)";
    assert(text.find(nrd_filter) != std::string::npos && !s.rt_debug_nrd_narrow);
    constexpr const char* nrd_detail = "NRD directional detail and re-jitter (debug)";
    assert(text.find(nrd_detail) != std::string::npos && !s.rt_debug_nrd_detail);
    activate(nrd_detail);
    assert(s.rt_debug_nrd_detail && !s.rt_debug_nrd_narrow && s.rt_path_denoiser == 2);
    activate(nrd_filter);
    assert(s.rt_debug_nrd_narrow && s.rt_debug_nrd_detail && s.upscaler == upscaler);
    activate(nrd_detail);
    assert(!s.rt_debug_nrd_detail && s.rt_debug_nrd_narrow);
    text = choose_combo("Denoiser", "DLSS Ray Reconstruction");
    assert(text.find(nrd_filter) == std::string::npos && text.find(nrd_detail) == std::string::npos);
    assert(text.find(nrd_reflections) == std::string::npos);
    assert(text.find(light_sampling) != std::string::npos && s.rt_light_sampling == LightSampling::Adaptive);
    s.rt_nrd_problem = nullptr;
    s.rt_active_denoiser = ActiveDenoiser::BuiltIn;
#endif

    constexpr const char* ssao_label = "Ambient occlusion (SSAO)";
    const auto* ssao = std::find_if(std::begin(BbSettings::Effects), std::end(BbSettings::Effects),
                                   [](const auto& effect) {
                                       return std::strcmp(effect.key, "effect_ssao") == 0;
                                   });
    assert(ssao != std::end(BbSettings::Effects));
    auto& ssao_saved = s.effects[ssao - std::begin(BbSettings::Effects)];
    assert(ssao_saved);
    text = tab("Graphics");
    assert(text.find("[ ] Ambient occlusion (SSAO)") != std::string::npos);
    assert(text.find("Path tracing replaces the game's ambient occlusion.") != std::string::npos);
    activate(ssao_label);
    assert(ssao_saved);
    // A pending first restart must not hide the stock effect or report stale renderer state.
    s.startup_rt_shadows = false;
    text = tab("Path tracing");
    assert(text.find("Restart the game to enable path tracing.") != std::string::npos);
    assert(text.find("Denoiser inactive") != std::string::npos);
    assert(text.find("Active denoiser:") == std::string::npos);
    text = tab("Graphics");
    assert(text.find("Path tracing replaces the game's ambient occlusion.") == std::string::npos);
    assert(text.find("[x] Ambient occlusion (SSAO)") != std::string::npos);
    activate(ssao_label);
    assert(!ssao_saved);
    activate(ssao_label);
    assert(ssao_saved);
    s.startup_rt_shadows = true;
    text = tab("Path tracing");

    assert(!s.rt_extra_indirect && !s.rt_extra_rough && s.rt_fog_quality == 2);
    check_sample_controls(text, false);
    check_moved_controls(text, false);
    assert(!s.rt_foliage && !s.rt_leaf_light && !s.rt_foliage_solid);
    assert(text.find("Light bounces") == std::string::npos);
    assert(text.find("Mesh marks") == std::string::npos);
    assert(text.find("Overall indirect strength") == std::string::npos);
    assert(text.find("Reset indirect lighting") == std::string::npos);
    assert(text.find(expanded_probabilistic) == std::string::npos);
    assert(text.find(later_lobes) == std::string::npos);
    assert(text.find(lamp_grid) == std::string::npos);
    assert(text.find(indirect_lamp_candidates) == std::string::npos);
    assert(text.find(lean_fog) == std::string::npos);
#ifdef BB_PT_PUBLIC
    assert(text.find(sharp_priority) != std::string::npos);
    assert(text.find(bounce_roulette) == std::string::npos);
    assert(text.find(share_cell_ray) == std::string::npos);
    assert(text.find(leaf_direct) == std::string::npos);
    assert(text.find(direct_materials) == std::string::npos);
    assert(text.find(direct_reflect) == std::string::npos);
    assert(text.find(direct_sharp) == std::string::npos);
    assert(text.find(rough_estimate) == std::string::npos);
    assert(text.find(full_rate_raygen) == std::string::npos);
    assert(text.find(reflection_pipeline) == std::string::npos);
    assert(text.find(main_pipeline) == std::string::npos);
    assert(text.find("World Editor") == std::string::npos);
    assert(text.find("Bounce colour retention") == std::string::npos);
    assert(text.find("Show RT geometry") == std::string::npos);
    assert(text.find("Show hidden meshes") == std::string::npos);
    assert(text.find("The game's sprites and overlays") == std::string::npos);
    assert(text.find("Stabilize rough reflections") == std::string::npos);
    assert(text.find("GPU-local reflection counters") == std::string::npos);
    assert(text.find("Marked glass only") == std::string::npos);
    assert(text.find("Stagger mesh index checks") == std::string::npos);
    assert(text.find("Selective ray origins") == std::string::npos);
    assert(text.find("Smaller fog physics area") == std::string::npos);
    assert(text.find("Update offscreen fog lighting less often") == std::string::npos);
    assert(text.find("Fewer nearby fog layers") == std::string::npos);
    assert(text.find("Parallel fog filter") == std::string::npos);
    assert(text.find("GPU-local fog counters") == std::string::npos);
    assert(text.find("GPU-local scene-light counters") == std::string::npos);
    assert(text.find("Foliage classification") == std::string::npos);
    assert(text.find("Combine lamp shadow checks") == std::string::npos);
    assert(text.find("GPU-local radiance cache counters") == std::string::npos);
    assert(text.find("Count live cache entries on GPU") == std::string::npos);
#else
    assert(text.find("Show local exposure gain map") == std::string::npos);
    assert(text.find("Path tracing view") == std::string::npos);
    const auto editor = tab("World Editor");
    check_reflection_controls(editor, false, true);
    assert(editor.find("Mesh marks") != std::string::npos);
    assert(editor.find("Lit sprites") != std::string::npos);
    constexpr const char* area_fog_controls[] = {
        "Fog appearance", "Use the defaults here", "Make this area's fog the defaults",
        "The game's own fog", "Fog density", "Far haze density", "Wisps in the fog",
        "Mist fog density", "Hint mist density", "Relit smoke fog amount", "Fog view (debug)"};
    for (const char* label : area_fog_controls) {
        assert(editor.find(label) != std::string::npos);
    }
    assert(editor.find("Fog appearance") < editor.find("The game's sprites and overlays"));
    assert(editor.find("Fog optimization") == std::string::npos);
    assert(editor.find("Update still fog every other frame") == std::string::npos);
    assert(editor.find("Test: settled fog") == std::string::npos);
    assert(editor.find("Fog quality") == std::string::npos);
    assert(editor.find("Reset indirect lighting") == std::string::npos);
    constexpr const char* highlight = "Highlight the picked mesh##pt";
    assert(!s.rt_pick_tint);
    activate(highlight);
    assert(s.rt_pick_tint);
    activate(highlight);
    assert(!s.rt_pick_tint);
    assert(editor.find("Show hidden meshes") != std::string::npos);
    assert(editor.find("The game's sprites and overlays") != std::string::npos);
    assert(!s.rt_show_hidden_meshes);
    activate("Show hidden meshes");
    assert(s.rt_show_hidden_meshes);
    activate("Show hidden meshes");
    assert(!s.rt_show_hidden_meshes);
    // The two layers can share an image. Restoring a hidden overlay must remain
    // possible after a new pick removes its row from the list under the cursor.
    constexpr unsigned long long layer = 0x123456789abcdef0ull;
    s.rt_sprite_probe_key[0] = layer;
    s.rt_sprite_probe_dims[0] = (512 << 16) | 256;
    s.rt_sprite_probe_overlay[0] = true;
    s.rt_sprite_probe_count = 1;
    const auto overlay = Frame();
    assert(overlay.find("Additive overlay 123456789abc, 512 x 256") != std::string::npos);
    s.rt_sprite_probe_count = 0;
    s.rt_sprite_hidden_key[0] = layer;
    s.rt_sprite_hidden_dims[0] = (512 << 16) | 256;
    s.rt_sprite_hidden_count = 1;
    const auto restored = Frame();
    assert(restored.find("Hidden textures") != std::string::npos);
    s.rt_sprite_hidden_count = 0;
    assert(editor.find("Water surface view") != std::string::npos);
    assert(editor.find("Path-traced water") == std::string::npos);
    check_moved_controls(editor, false);
    assert(editor.find("Show local exposure gain map") == std::string::npos);
    assert(editor.find("Path tracing view") == std::string::npos);

    // The editor keeps the pending mark until another tab cancels it.
    s.rt_sun_action = 0;
    BbOverlay::sun_marking = true;
    Frame();
    assert(BbOverlay::sun_marking && s.rt_sun_action == 0);
    text = tab("Debug");
    assert(!BbOverlay::sun_marking && s.rt_sun_action == 7);
    const bool fog_was_on = s.rt_fog;
    assert(text.find(std::string("[x] ") + smooth_fog) != std::string::npos);
    assert(text.find(std::string("[x] ") + smooth_fog_rows) != std::string::npos);
    s.rt_fog = false;
    activate(smooth_fog);
    activate(smooth_fog_rows);
    assert(s.rt_debug_smooth_fog_surfaces && s.rt_debug_smooth_fog_rows);
    s.rt_fog = true;
    activate(smooth_fog);
    assert(!s.rt_debug_smooth_fog_surfaces && s.rt_debug_smooth_fog_rows);
    activate(smooth_fog_rows);
    assert(!s.rt_debug_smooth_fog_surfaces && !s.rt_debug_smooth_fog_rows);
    activate(smooth_fog);
    assert(s.rt_debug_smooth_fog_surfaces && !s.rt_debug_smooth_fog_rows);
    activate(smooth_fog_rows);
    assert(s.rt_debug_smooth_fog_surfaces && s.rt_debug_smooth_fog_rows);
    activate(smooth_fog);
    activate(smooth_fog_rows);
    s.rt_fog = fog_was_on;
    assert(text.find(std::string("[x] ") + water_tint_fade) != std::string::npos);
    assert(text.find("Full-precision water color") == std::string::npos);
    assert(s.rt_water_original_tint_fade && !s.rt_water_full_color);
    activate(water_tint_fade);
    assert(!s.rt_water_original_tint_fade && !s.rt_water_full_color);
    assert(Frame().find(std::string("[ ] ") + water_tint_fade) != std::string::npos);
    s.rt_water_full_color = true;
    activate(water_tint_fade);
    assert(s.rt_water_original_tint_fade && s.rt_water_full_color);
    s.rt_water_full_color = false;
    activate(water_tint_fade);
    assert(!s.rt_water_original_tint_fade);
    assert(text.find(std::string("[ ] ") + lean_fog) != std::string::npos);
    assert(!s.rt_debug_lean_fog);
    activate(lean_fog);
    assert(s.rt_debug_lean_fog);
    assert(Frame().find(std::string("[x] ") + lean_fog) != std::string::npos);
    activate(lean_fog);
    assert(!s.rt_debug_lean_fog);
    assert(text.find("Mesh marks") == std::string::npos);
    assert(text.find("PT Quality") == std::string::npos);
    constexpr const char* reset_indirect = "Reset indirect lighting";
    constexpr const char* diffuse_picture = "Use the previous frame for diffuse bounces";
    constexpr const char* picture_paused = "Previous-frame bounces are paused";
    constexpr const char* stagger_indices = "Stagger mesh index checks";
    assert(s.rt_path_denoiser == 1);
    const auto saved_sampling = s.rt_light_sampling.load();
    const auto active_sampling = s.rt_active_light_sampling.load();
    const auto active_denoiser = s.rt_active_denoiser.load();
    s.rt_active_denoiser = ActiveDenoiser::RayReconstruction;
    const bool saved_half_bounce = s.rt_half_bounce;
    s.rt_half_bounce = true;
    const bool saved_reflect = s.rt_reflect;
    s.rt_reflect = true;
    for (const auto mode : {LightSampling::Standard, LightSampling::R2, LightSampling::Adaptive,
                            LightSampling::RestirGi, LightSampling::Probabilistic}) {
        s.rt_light_sampling = s.rt_active_light_sampling = mode;
        text = Frame();
        for (const char* label : {"Indirect lighting", "Overall indirect strength",
                                  "Bounce surface brightness", "Bounce colour retention",
                                  "Skylight contribution", "Sun/moon bounce", "Lamp bounce",
                                  reset_indirect}) {
            assert(text.find(label) != std::string::npos);
        }
        for (const char* label : {"Fast Probabilistic trace", sharp_priority,
                                  expanded_probabilistic, later_lobes, full_rate_raygen}) {
            assert(text.find(label) == std::string::npos);
        }
        assert(text.find(main_pipeline) != std::string::npos);
        if (mode != LightSampling::Probabilistic) {
            check_disabled_combo(main_pipeline);
        }
    }
    assert(s.rt_debug_main_pipeline == 1 && s.rt_active_main_pipeline == 0);
    assert(Frame().find("Main pipeline in use: Compute") != std::string::npos);
    choose_combo(main_pipeline, "Compute");
    assert(s.rt_debug_main_pipeline == 0);
    choose_combo(main_pipeline, "Ray generation");
    assert(s.rt_debug_main_pipeline == 1 && s.rt_debug_reflection_pipeline == 0);
    s.rt_active_main_pipeline = 1;
    assert(Frame().find("Main pipeline in use: Ray generation") != std::string::npos);
    choose_combo(main_pipeline, "Ray generation + SER");
    assert(s.rt_debug_main_pipeline == 2 && s.rt_debug_reflection_pipeline == 0);
    s.rt_active_main_pipeline = 2;
    assert(Frame().find("Main pipeline in use: Ray generation + SER") != std::string::npos);
    s.rt_active_main_pipeline = 0;
    assert(Frame().find("Main pipeline in use: Compute") != std::string::npos);
    s.rt_half_bounce = false;
    check_disabled_combo(main_pipeline);
    s.rt_half_bounce = true;
    s.rt_path_denoiser = 0;
    check_disabled_combo(main_pipeline);
    s.rt_path_denoiser = 1;
    s.rt_light_sampling = LightSampling::Standard;
    check_disabled_combo(main_pipeline);
    s.rt_light_sampling = LightSampling::Probabilistic;
    choose_combo(main_pipeline, "Compute");
    assert(s.rt_debug_main_pipeline == 0);
    s.rt_reflect = false;
    check_disabled_combo(main_pipeline);
    s.rt_reflect = true;
    s.rt_half_bounce = false;
    assert(Frame().find(full_rate_raygen) == std::string::npos);
    check_disabled_combo(main_pipeline);
    assert(s.rt_debug_main_pipeline == 0);
    assert(Frame().find("Main pipeline in use: Compute") != std::string::npos);
    s.rt_active_main_pipeline = 1;
    assert(Frame().find("Main pipeline in use: Ray generation") != std::string::npos);
    s.rt_active_main_pipeline = 0;
    s.rt_half_bounce = true;

    assert(s.rt_debug_reflection_pipeline == 0);
    assert(Frame().find(reflection_pipeline) != std::string::npos);
    check_disabled_combo(reflection_pipeline);
    assert(Frame().find("Reflection pipeline in use: Compute") != std::string::npos);
    s.rt_prioritize_sharp_reflections = false;
    choose_combo(reflection_pipeline, "Ray generation");
    assert(s.rt_debug_reflection_pipeline == 1);
    s.rt_active_reflection_pipeline = 1;
    assert(Frame().find("Reflection pipeline in use: Ray generation") != std::string::npos);
    choose_combo(reflection_pipeline, "Ray generation + SER");
    assert(s.rt_debug_reflection_pipeline == 2);
    s.rt_active_reflection_pipeline = 2;
    assert(Frame().find("Reflection pipeline in use: Ray generation + SER") != std::string::npos);
    s.rt_active_reflection_pipeline = 0;
    assert(Frame().find("Reflection pipeline in use: Compute") != std::string::npos);

    const int saved_bounce_count = s.rt_bounce_count;
    const bool saved_foliage = s.rt_foliage;
    const bool saved_leaf_light = s.rt_leaf_light;
    s.rt_bounce_count = 2;
    s.rt_foliage = true;
    s.rt_leaf_light = true;
    auto check_reflection_materials_disabled = [&] {
        for (const char* label : {direct_reflect, direct_sharp, rough_estimate}) {
            assert(Frame().find(label) != std::string::npos);
            activate(label);
        }
        assert(!s.rt_debug_direct_reflect && !s.rt_debug_direct_sharp && !s.rt_debug_rough_estimate);
    };
    auto check_experiments_disabled = [&] {
        check_reflection_materials_disabled();
        for (const char* label : {bounce_roulette, share_cell_ray, leaf_direct, direct_materials}) {
            assert(Frame().find(label) != std::string::npos);
            activate(label);
        }
        assert(!s.rt_debug_bounce_roulette && !s.rt_debug_share_cell_ray);
        assert(!s.rt_debug_leaf_direct && !s.rt_debug_direct_materials);
    };
    // The legacy reflection comparison pauses the expanded-sampling experiments.
    check_experiments_disabled();
    s.rt_prioritize_sharp_reflections = true;
    check_disabled_combo(reflection_pipeline);
    assert(s.rt_debug_reflection_pipeline == 2);
    activate(share_cell_ray);
    assert(s.rt_debug_share_cell_ray);
    activate(share_cell_ray);
    s.rt_prioritize_sharp_reflections = false;
    choose_combo(reflection_pipeline, "Compute");
    assert(s.rt_debug_reflection_pipeline == 0);
    choose_combo(main_pipeline, "Ray generation + SER");
    check_experiments_disabled();
    choose_combo(main_pipeline, "Ray generation");
    s.rt_reflect = false;
    check_disabled_combo(reflection_pipeline);
    check_experiments_disabled();
    s.rt_reflect = true;
    s.rt_path_denoiser = 0;
    check_disabled_combo(reflection_pipeline);
    check_experiments_disabled();
    s.rt_path_denoiser = 1;
    s.rt_light_sampling = LightSampling::Standard;
    check_disabled_combo(reflection_pipeline);
    check_experiments_disabled();
    s.rt_light_sampling = LightSampling::Probabilistic;

    s.rt_bounce_count = 1;
    activate(leaf_direct);
    activate(direct_materials);
    assert(!s.rt_debug_leaf_direct && !s.rt_debug_direct_materials);
    activate(bounce_roulette);
    assert(!s.rt_debug_bounce_roulette);
    activate(share_cell_ray);
    assert(s.rt_debug_share_cell_ray);
    activate(share_cell_ray);
    assert(!s.rt_debug_share_cell_ray);

    s.rt_bounce_count = 2;
    for (bool half_rate : {false, true}) {
        s.rt_half_bounce = half_rate;
        activate(leaf_direct);
        assert(s.rt_debug_leaf_direct == half_rate && !s.rt_debug_direct_materials);
        activate(direct_materials);
        assert(s.rt_debug_leaf_direct == half_rate && s.rt_debug_direct_materials == half_rate);
        activate(leaf_direct);
        assert(!s.rt_debug_leaf_direct && s.rt_debug_direct_materials == half_rate);
        activate(direct_materials);
        assert(!s.rt_debug_direct_materials);
        activate(bounce_roulette);
        assert(s.rt_debug_bounce_roulette && !s.rt_debug_share_cell_ray);
        activate(share_cell_ray);
        assert(s.rt_debug_bounce_roulette && s.rt_debug_share_cell_ray);
        activate(bounce_roulette);
        activate(share_cell_ray);
        assert(!s.rt_debug_bounce_roulette && !s.rt_debug_share_cell_ray);
    }
    for (auto* required : {&s.rt_foliage, &s.rt_leaf_light}) {
        *required = false;
        activate(leaf_direct);
        activate(direct_materials);
        assert(!s.rt_debug_leaf_direct && s.rt_debug_direct_materials);
        activate(direct_materials);
        assert(!s.rt_debug_direct_materials);
        *required = true;
    }
    for (auto* diagnostic : {&s.rt_debug_solid_moon, &s.rt_debug_cutout_mask,
                             &s.rt_debug_share_cell_ray}) {
        *diagnostic = true;
        check_reflection_materials_disabled();
        *diagnostic = false;
    }
    const bool saved_half_rate = s.rt_half_bounce;
    s.rt_bounce_count = 1;
    for (bool half_rate : {false, true}) {
        s.rt_half_bounce = half_rate;
        activate(rough_estimate);
        assert(!s.rt_debug_rough_estimate);
        activate(direct_sharp);
        assert(s.rt_debug_direct_sharp && !s.rt_debug_direct_reflect);
        activate(rough_estimate);
        assert(!s.rt_debug_rough_estimate);
        activate(direct_reflect);
        assert(s.rt_debug_direct_reflect && s.rt_debug_direct_sharp);
        activate(direct_sharp);
        assert(s.rt_debug_direct_reflect && !s.rt_debug_direct_sharp);
        activate(rough_estimate);
        assert(s.rt_debug_rough_estimate && !s.rt_debug_direct_materials);
        activate(rough_estimate);
        activate(direct_reflect);
        assert(!s.rt_debug_rough_estimate && !s.rt_debug_direct_reflect);
    }
    s.rt_half_bounce = saved_half_rate;
    s.rt_bounce_count = 2;
    for (auto* diagnostic : {&s.rt_debug_solid_moon, &s.rt_debug_cutout_mask}) {
        *diagnostic = true;
        activate(leaf_direct);
        activate(direct_materials);
        assert(!s.rt_debug_leaf_direct && !s.rt_debug_direct_materials);
        *diagnostic = false;
    }
    s.rt_foliage = saved_foliage;
    s.rt_leaf_light = saved_leaf_light;
    s.rt_prioritize_sharp_reflections = true;
    s.rt_bounce_count = saved_bounce_count;
    s.rt_reflect = saved_reflect;
    s.rt_half_bounce = saved_half_bounce;
    s.rt_light_sampling = saved_sampling;
    s.rt_active_light_sampling = active_sampling;
    s.rt_active_denoiser = active_denoiser;

    const bool saved_picture = s.rt_debug_diffuse_picture;
    s.rt_debug_diffuse_picture = true;
    assert(Frame().find(std::string("[x] ") + diffuse_picture) != std::string::npos);
    for (auto* source : {&s.rt_debug_indirect_strength, &s.rt_debug_sun_bounce,
                         &s.rt_debug_lamp_bounce}) {
        *source = 0.5f;
        text = Frame();
        assert(text.find(picture_paused) != std::string::npos);
        assert(text.find(std::string("[ ] ") + diffuse_picture) != std::string::npos);
        activate(diffuse_picture);
        assert(s.rt_debug_diffuse_picture);
        *source = 1.0f;
    }
    s.rt_debug_indirect_strength = s.rt_debug_sun_bounce = s.rt_debug_lamp_bounce = 0.75f;
    s.rt_debug_bounce_brightness = s.rt_debug_sky_bounce = 1.25f;
    s.rt_debug_bounce_colour = 0.25f;
    activate(reset_indirect);
    assert(s.rt_debug_indirect_strength == 1.0f && s.rt_debug_bounce_brightness == 1.0f &&
           s.rt_debug_bounce_colour == 0.0f && s.rt_debug_sky_bounce == 1.0f &&
           s.rt_debug_sun_bounce == 1.0f && s.rt_debug_lamp_bounce == 1.0f);
    text = Frame();
    assert(text.find(picture_paused) == std::string::npos);
    assert(text.find(std::string("[x] ") + diffuse_picture) != std::string::npos);
    s.rt_debug_diffuse_picture = saved_picture;
    constexpr const char* gain_map = "Show local exposure gain map";
    constexpr const char* marked_glass = "Marked glass only";
    constexpr const char* selective_origins = "Selective ray origins";
    constexpr const char* combined_lamp_core = "Combine lamp shadow checks";
    constexpr const char* path_view = "Path tracing view";
    constexpr const char* rt_geometry = "Show RT geometry";
    constexpr const char* baked_light = "Hide the game's baked light";
    constexpr const char* baked_reflections = "Hide the game's baked reflections";
    constexpr const char* measure_baked = "Measure the game's baked light (log)";
    assert(text.find(gain_map) != std::string::npos);
    assert(text.find(stabilize) == std::string::npos);
    assert(text.find(marked_glass) == std::string::npos);
    assert(text.find(stagger_indices) == std::string::npos);
    assert(text.find(selective_origins) != std::string::npos);
    assert(text.find(foliage_classification) == std::string::npos);
    assert(text.find(combined_lamp_core) != std::string::npos);
    assert(!s.rt_debug_combined_lamp_core);
    const bool saved_lamp_core_characters = s.rt_lamp_core_characters;
    s.rt_lamp_core_characters = false;
    activate(combined_lamp_core);
    assert(!s.rt_debug_combined_lamp_core);
    s.rt_lamp_core_characters = true;
    activate(combined_lamp_core);
    assert(s.rt_debug_combined_lamp_core);
    s.rt_lamp_core_characters = false;
    activate(combined_lamp_core);
    assert(s.rt_debug_combined_lamp_core);
    s.rt_lamp_core_characters = true;
    activate(combined_lamp_core);
    assert(!s.rt_debug_combined_lamp_core);
    s.rt_lamp_core_characters = saved_lamp_core_characters;
    assert(text.find(lamp_grid) != std::string::npos && s.rt_debug_lamp_grid == 0);
    choose_combo(lamp_grid, "Radiance cache only");
    assert(s.rt_debug_lamp_grid == 1);
    choose_combo(lamp_grid, "Radiance cache and secondary hits");
    assert(s.rt_debug_lamp_grid == 2);
    choose_combo(lamp_grid, "Off");
    assert(s.rt_debug_lamp_grid == 0);
    assert(text.find(indirect_lamp_candidates) != std::string::npos);
    assert(s.rt_debug_indirect_lamp_candidates == 0);
    const int saved_lamp_rays = s.rt_lamp_rays;
    s.rt_lamp_rays = 1;
    choose_combo(indirect_lamp_candidates, "About 8");
    assert(s.rt_debug_indirect_lamp_candidates == 8 && s.rt_debug_lamp_grid == 0);
    choose_combo(indirect_lamp_candidates, "About 8 (radiance cache only)");
    assert(s.rt_debug_indirect_lamp_candidates == BbSettings::Values::CacheOnlyLampCandidates);
    s.rt_lamp_rays = 0;
    check_disabled_combo(indirect_lamp_candidates);
    assert(s.rt_debug_indirect_lamp_candidates == BbSettings::Values::CacheOnlyLampCandidates);
    s.rt_lamp_rays = 2;
    choose_combo(indirect_lamp_candidates, "About 16");
    assert(s.rt_debug_indirect_lamp_candidates == 16);
    choose_combo(indirect_lamp_candidates, "All candidates");
    assert(s.rt_debug_indirect_lamp_candidates == 0);
    s.rt_lamp_rays = saved_lamp_rays;
    assert(text.find("GPU-local radiance cache counters") == std::string::npos);
    assert(text.find("Count live cache entries on GPU") == std::string::npos);
    assert(text.find(rt_geometry) != std::string::npos);
    assert(text.find(baked_light) != std::string::npos);
    assert(text.find(baked_reflections) != std::string::npos);
    assert(text.find(measure_baked) != std::string::npos);
    check_reflection_controls(text, false, false);
    assert(s.rt_path_view == 0);
    choose_combo(path_view, "Indirect light only");
    assert(s.rt_path_view == 2);
    choose_combo(path_view, "All light");
    assert(s.rt_path_view == 0);
    assert(s.rt_reflect && !s.rt_stable_reflections);
    assert(!s.rt_debug_selective_origins);
    const bool saved_precise_ray_origins = s.rt_precise_ray_origins;
    const bool saved_precise_reflection_origins = s.rt_precise_reflection_origins;
    s.rt_precise_ray_origins = false;
    s.rt_precise_reflection_origins = false;
    activate(selective_origins);
    assert(!s.rt_debug_selective_origins);
    s.rt_reflect = false;
    s.rt_precise_reflection_origins = true;
    activate(selective_origins);
    assert(!s.rt_debug_selective_origins);
    s.rt_precise_ray_origins = true;
    activate(selective_origins);
    assert(s.rt_debug_selective_origins);
    s.rt_precise_ray_origins = false;
    s.rt_reflect = true;
    activate(selective_origins);
    assert(!s.rt_debug_selective_origins);
    s.rt_precise_ray_origins = saved_precise_ray_origins;
    s.rt_precise_reflection_origins = saved_precise_reflection_origins;
    for (const char* label : {"Smaller fog physics area", "Update offscreen fog lighting less often",
                              "Fewer nearby fog layers", "Parallel fog filter",
                              "GPU-local reflection counters", "GPU-local fog counters",
                              "GPU-local scene-light counters", "Fog quality", "Fog view (debug)"}) {
        assert(text.find(label) == std::string::npos);
    }
    assert(tab("World Editor").find("Mesh marks") != std::string::npos);
    s.rt_sun_action = 0;
    BbOverlay::sun_marking = true;
    text = tab("Volumetric fog");
    assert(!BbOverlay::sun_marking && s.rt_sun_action == 7);
    assert(text.find("Mesh marks") == std::string::npos);
    assert(text.find(path_view) == std::string::npos);

    text = tab("Post-processing");
    assert(text.find("Sharpening (RCAS)") != std::string::npos);
    assert(text.find("After tone mapping") != std::string::npos);
    assert(!s.post.sharpness);
    assert(text.find("Mesh marks") == std::string::npos);
    assert(text.find(gain_map) == std::string::npos);
    assert(text.find("PT Quality") == std::string::npos);
    assert(text.find("Upscaler") == std::string::npos);
    check_exposure_controls(text, true);
    assert(s.post.style == 0);
    check_disabled_combo("Tone response");
    constexpr const char* contrast = "Stronger Realism contrast (debug)";
    assert(Frame().find(contrast) == std::string::npos && !s.post.strong_realism);
    text = choose_combo("Style", "Realism", 1);
    assert(text.find(contrast) != std::string::npos);
    activate(contrast);
    assert(s.post.strong_realism && s.post.strength[1] == 100);
    assert(choose_combo("Tone response", "Neutral", 2).find(contrast) == std::string::npos);
    choose_combo("Tone response", "Preset", 0);
    activate(contrast);
    assert(!s.post.strong_realism);
    assert(choose_combo("Style", "Gothic", 2).find(contrast) == std::string::npos);
    assert(s.post.style == 2);
    choose_combo("Tone response", "Filmic", 3);
    assert(s.post.tone == 3);
    assert(Frame().find("Filmic overrides each style") != std::string::npos);
    assert(!s.post.split && Frame().find("No color grade on the last frame.") != std::string::npos);
    s.post.graded = true;
    activate("Split grade");
    assert(s.post.split && Frame().find("Original left, style right") != std::string::npos);
    activate("Split grade");
    assert(!s.post.split && Frame().find("Color grade active") != std::string::npos);
    activate("Hold for Original");
    assert(s.post.compare);
    Frame();
    assert(!s.post.compare);
    activate("Hold for Original");
    tab("Volumetric fog");
    assert(!s.post.compare);
    tab("Post-processing");
    activate("Hold for Original");
    assert(s.post.compare);
    io.AddFocusEvent(false);
    Frame();
    assert(!s.post.compare);
    io.AddFocusEvent(true);
    Frame();
    activate("Hold for Original");
    assert(s.post.compare);
    BbOverlay::SetOpen(false);
    assert(!s.post.compare);
    BbOverlay::SetOpen(true);
    text = tab("Path tracing");
    assert(text.find("Sharpening (RCAS)") == std::string::npos);
#endif
    text = choose_quality("Custom");
    check_sample_controls(text, true);
    check_moved_controls(text, true);
    check_reflection_controls(text, true, false);
    assert(text.find("Disable fill lights") != std::string::npos);
    assert(text.find("Show local exposure gain map") == std::string::npos);
    assert(text.find("The game's own fog") == std::string::npos);
    assert(text.find("Far haze density") == std::string::npos);
    assert(text.find("Light bounces") != std::string::npos);
#ifdef BB_PT_PUBLIC
    for (const char* label : {"Experimental light sampling", "Debug sampling selected", "ReSTIR",
                              "NRD", "SHaRC", "Mesh marks", "World Editor"}) {
        assert(text.find(label) == std::string::npos);
    }
    text = tab("Post-processing");
    check_exposure_controls(text, true);
    assert(text.find("Sharpening (RCAS)") != std::string::npos);
    assert(text.find("After tone mapping") != std::string::npos);
    text = choose_combo("Style", "Realism", 1);
    assert(s.post.style == 1);
    assert(text.find("Stronger Realism contrast") == std::string::npos);
    assert(text.find("Split grade") != std::string::npos);
    activate("Split grade");
    assert(s.post.split);
    activate("Split grade");
    assert(!s.post.split);
    activate("Hold for Original");
    assert(s.post.compare);
    choose_combo("Tone response", "Filmic", 3);
    assert(s.post.tone == 3);
    text = tab("Path tracing");
    assert(!s.post.compare);
#endif
    assert(text.find("Game lamps") == std::string::npos);
    assert(text.find("Fog optimization") == std::string::npos);
    assert(text.find("Fog quality") == std::string::npos);
    assert(text.find("Keep game's own fog") == std::string::npos);
    assert(text.find(stabilize) != std::string::npos);
    // Exercise the widgets through navigation with their prerequisites off and on.
    s.rt_reflect = true;
    activate(stabilize);
    assert(s.rt_stable_reflections);
    activate(stabilize);
    assert(!s.rt_stable_reflections);
    activate(stabilize);
    activate(extra_indirect);
    activate(extra_rough);
    assert(!s.rt_extra_indirect && !s.rt_extra_rough && s.rt_fog_quality == 2);
    assert(s.rt_water);
    activate(pt_water);
    assert(!s.rt_water && !s.rt_fog && s.rt_fog_quality == 2);
    activate(pt_water);
    assert(s.rt_water && !s.rt_fog && s.rt_fog_quality == 2);

    constexpr const char* fog_tab = "Volumetric fog";
    constexpr const char* pair_layers = "Fewer nearby fog layers";
    constexpr const char* parallel_filter = "Parallel fog filter";
    constexpr const char* physics_area = "Fog physics area";
    constexpr const char* still_updates = "Update still fog every other frame";
    constexpr const char* offscreen_updates = "Update offscreen fog lighting less often";
    text = tab(fog_tab);
    for (const char* label : {"Fog optimization", physics_area, still_updates, offscreen_updates,
                              pair_layers, parallel_filter, "Close", "Quit game"}) {
        assert(text.find(label) != std::string::npos);
    }
#ifndef BB_PT_PUBLIC
    for (const char* label : area_fog_controls) {
        assert(text.find(label) == std::string::npos);
    }
#endif
    assert(text.find("The game's sprites and overlays") == std::string::npos);
    check_disabled_combo(fog_quality);
    activate(keep_game_fog);
    activate(still_updates);
    activate(offscreen_updates);
    activate(pair_layers);
    activate(parallel_filter);
    assert(!s.rt_keep_game_fog && s.rt_fog_rest && !s.rt_fog_slow_offscreen &&
           !s.rt_fog_pair_near_layers && !s.rt_fog_parallel_filter);
    activate("Volumetric fog##pt");
    assert(s.rt_fog);
    activate(keep_game_fog);
    assert(s.rt_keep_game_fog);
#ifndef BB_PT_PUBLIC
    assert(tab("World Editor").find("Keep game's own fog overrides") != std::string::npos);
    tab(fog_tab);
#endif
    activate(keep_game_fog);
    assert(!s.rt_keep_game_fog);
#ifndef BB_PT_PUBLIC
    assert(tab("World Editor").find("Keep game's own fog overrides") == std::string::npos);
    tab(fog_tab);
#endif
    activate(still_updates);
    activate(pair_layers);
    activate(parallel_filter);
    assert(!s.rt_fog_rest && s.rt_fog_pair_near_layers && s.rt_fog_parallel_filter);
    // Injected activation bypasses keyboard focus rules for disabled sliders. Check that
    // changing the other fog options preserves the area, then focus it after enabling physics.
    assert(!s.rt_fog_physics && s.rt_fog_physics_area == 21);
    activate("Fog physics##pt");
    assert(s.rt_fog_physics);
    activate(physics_area);
    assert(ImGui::GetActiveID() == window->GetID(physics_area));
    ImGui::ClearActiveID();
    activate(offscreen_updates);
    assert(s.rt_fog_slow_offscreen);
    activate("Fog physics##pt");
    assert(!s.rt_fog_physics);
#ifndef BB_PT_PUBLIC
    // Releasing a fog edit while switching from the editor still saves it.
    tab("World Editor");
    BbOverlay::FogEdit::Set(BbOverlay::FogEdit::Key::Density, 0.01f);
    assert(s.rt_fog_action == 1);
    tab(fog_tab);
    assert(s.rt_fog_action == 2);
    s.rt_fog_action = 0;
    s.rt_fog_edit_mask = 0;
#endif
    constexpr const char* fog_levels[BbSettings::FogQualityCount] = {
        "Coarse (fast)", "Normal", "Fine", "Very fine (slow)", "Ultra (slowest)"};
    for (int level = 0; level < BbSettings::FogQualityCount; ++level) {
        choose_combo(fog_quality, fog_levels[level]);
        assert(s.rt_fog_quality == level);
    }
    choose_combo(fog_quality, "Normal");
    assert(s.rt_fog_quality == 1);
    tab("Path tracing");
    s.rt_bounce_count = 2;
    s.rt_reflect_rays = 2;
    activate(extra_indirect);
    activate(extra_rough);
    assert(s.rt_extra_indirect && s.rt_extra_rough);
    activate(pt_water);
    assert(!s.rt_water && s.rt_fog && s.rt_fog_quality == 1);
    activate("Glass refraction");
    assert(!s.rt_glass_refraction_on);
    activate("See-through glass");
    activate("Glass refraction");
    assert(!s.rt_glass_see_through && !s.rt_glass_refraction_on);
    activate("Light through glass");
    activate("See-through glass");
    assert(!s.rt_glass_through && !s.rt_glass_see_through);
    activate("Light through glass");
    activate("See-through glass");
    activate("Glass refraction");
    assert(s.rt_glass_through && s.rt_glass_see_through && s.rt_glass_refraction_on);
    activate("Metal reflections");
    activate("Full-res mirror reflections");
    assert(!s.rt_metal_reflections && !s.rt_reflect_sharp);
    activate("Metal reflections");
    activate("Full-res mirror reflections");
    assert(s.rt_metal_reflections && s.rt_reflect_sharp);
    activate(reflections);
    assert(!s.rt_reflect && s.rt_fog);
    const bool original_metal_highlights = s.rt_sharp_metal;
    activate("Sharp metal highlights");
    assert(s.rt_sharp_metal != original_metal_highlights);
    activate("Sharp metal highlights");
    assert(s.rt_sharp_metal == original_metal_highlights);
    activate(stabilize);
    assert(s.rt_stable_reflections);
    activate(extra_rough);
    activate(pt_water);
    assert(!s.rt_water);
    tab(fog_tab);
    activate("Volumetric fog##pt");
    assert(!s.rt_fog && !s.rt_reflect);
    activate("Volumetric fog##pt");
    assert(s.rt_fog && !s.rt_reflect);
    choose_combo(fog_quality, "Fine");
    assert(s.rt_fog_quality == 2);
    choose_combo(fog_quality, "Normal");
    assert(s.rt_extra_rough && s.rt_fog_quality == 1);
    activate(keep_game_fog);
    assert(s.rt_keep_game_fog);
    activate(keep_game_fog);
    activate(still_updates);
    activate(offscreen_updates);
    activate(pair_layers);
    activate(parallel_filter);
    assert(s.rt_fog_rest && !s.rt_fog_slow_offscreen &&
           !s.rt_fog_pair_near_layers && !s.rt_fog_parallel_filter);
    activate(still_updates);
    activate(offscreen_updates);
    activate(pair_layers);
    activate(parallel_filter);
    assert(!s.rt_keep_game_fog && !s.rt_fog_rest && s.rt_fog_slow_offscreen &&
           s.rt_fog_pair_near_layers && s.rt_fog_parallel_filter);
    tab("Path tracing");
    // These families work with neither fog nor reflections enabled.
    s.rt_fog = false;
    s.rt_player_light_off = s.rt_fill_lights_off = false;
    s.rt_gi_eye = s.rt_eye_local = s.rt_glare = false;
    activate(player_light);
    activate(fill_lights);
    activate(leaf_light);
    activate(solid_leaves);
    check_disabled_combo(foliage_classification);
    assert(!s.rt_manual_static_foliage);
    tab("Post-processing");
    activate(local_exposure);
    assert(s.rt_player_light_off && s.rt_fill_lights_off);
    assert(!s.rt_leaf_light && !s.rt_foliage_solid && !s.rt_eye_local);
    activate(glare);
    assert(s.rt_glare && !s.rt_gi_eye);
    activate(eye);
    activate(local_exposure);
    tab("Path tracing");
    activate(foliage);
    choose_combo(foliage_classification, "Marks only");
    assert(s.rt_manual_static_foliage);
#ifndef BB_PT_PUBLIC
    constexpr const char* marks_only_hint = "Choose Foliage and Every copy of its model to mark all matching plants.";
    assert(tab("World Editor").find(marks_only_hint) != std::string::npos);
    tab("Path tracing");
#endif
    choose_combo(foliage_classification, "Automatic");
    assert(!s.rt_manual_static_foliage);
#ifndef BB_PT_PUBLIC
    assert(tab("World Editor").find(marks_only_hint) == std::string::npos);
    tab("Path tracing");
#endif
    choose_combo(foliage_classification, "Marks only");
    activate(leaf_light);
    activate(solid_leaves);
    assert(s.rt_gi_eye && s.rt_eye_local);
    assert(s.rt_foliage && s.rt_leaf_light && s.rt_foliage_solid);
    s.rt_fog = true;
    s.rt_reflect = true;
    text = choose_quality("Med");
    check_sample_controls(text, false);
    assert(!s.rt_water);
    assert(s.rt_fog && !s.rt_fog_physics && !s.rt_reactive_mist);
    assert(text.find(foliage_classification) == std::string::npos);
    assert(s.rt_manual_static_foliage);
    text = tab(fog_tab);
    assert(text.find("Fog quality") == std::string::npos);
    assert(text.find("Select Custom in Path tracing") != std::string::npos);
    assert(s.rt_fog_pair_near_layers && s.rt_fog_parallel_filter);
    activate(pair_layers);
    assert(!s.rt_fog_pair_near_layers);
    activate(pair_layers);
    assert(s.rt_fog_pair_near_layers);
    tab("Path tracing");
    assert(s.rt_foliage && !s.rt_leaf_light && s.rt_foliage_solid);
    assert(!s.rt_extra_indirect && !s.rt_extra_rough && s.rt_fog_quality == 2);
    check_sample_controls(choose_quality("Ultra"), false);
    assert(!s.rt_water);
    assert(!s.rt_half_bounce && s.rt_reflect_rays == 8);
    assert(s.rt_foliage && s.rt_leaf_light && !s.rt_foliage_solid);
    assert(s.rt_extra_indirect && s.rt_extra_rough && s.rt_fog_quality == 4);
    check_sample_controls(choose_quality("High"), false);
    assert(!s.rt_water);
    assert(s.rt_half_bounce && s.rt_fog_physics);
    assert(s.rt_foliage && s.rt_leaf_light && !s.rt_foliage_solid);
    assert(s.rt_extra_indirect && !s.rt_extra_rough && s.rt_fog_quality == 4);
    check_sample_controls(choose_quality("Custom"), true);
    assert(!s.rt_water);
    assert(s.rt_fog && s.rt_bounce_count == 2);
    assert(s.rt_foliage && s.rt_leaf_light && s.rt_foliage_solid);
    assert(s.rt_gi_eye && s.rt_eye_local && s.rt_glare);
    assert(s.rt_player_light_off && s.rt_fill_lights_off);
    assert(s.rt_extra_indirect && s.rt_extra_rough && s.rt_fog_quality == 1);
    assert(s.preset == scale && s.upscaler == upscaler);
    assert(s.rt_path_denoiser == 1);
    assert(s.rt_fog_pair_near_layers && s.rt_fog_parallel_filter);
    assert(s.rt_manual_static_foliage);
    assert(s.rt_stable_reflections);
    // Closing the menu saves the rendering preferences.
    BbOverlay::SetOpen(false);
    std::ifstream saved_config(path);
    const std::string config((std::istreambuf_iterator<char>(saved_config)), {});
    assert(config.find("rt_prioritize_sharp_reflections=1") != std::string::npos);
    assert(config.find("rt_stable_reflections=1") != std::string::npos);
    assert(config.find("rt_light_sampling=probabilistic") != std::string::npos);
    assert(config.find("rt_manual_static_foliage=1") != std::string::npos);
    assert(config.find("rt_fog_physics_area=21") != std::string::npos);
    assert(config.find("rt_fog_rest=0") != std::string::npos);
    assert(config.find("rt_fog_slow_offscreen=1") != std::string::npos);
    assert(config.find("rt_fog_pair_near_layers=1") != std::string::npos);
    assert(config.find("rt_fog_parallel_filter=1") != std::string::npos);
    assert(config.find("rt_debug_smooth_fog_surfaces") == std::string::npos);
    assert(config.find("rt_debug_smooth_fog_rows") == std::string::npos);
    assert(config.find("rt_water_original_tint_fade") == std::string::npos);
#ifndef BB_PT_PUBLIC
    assert(!s.rt_water_original_tint_fade);
#endif
    saved_config.close();
    BbOverlay::SetOpen(true);
    tab("Path tracing");
#ifndef BB_PT_PUBLIC
    s.rt_debug_indirect_lamp_candidates = BbSettings::Values::CacheOnlyLampCandidates;
    s.rt_debug_lean_fog = true;
#endif
    BbOverlay::TogglePathTracing(); // Same switch as the F10 event handler.
    assert(!s.rt_path && !s.rt_shadows);
    text = Frame();
    assert(text.find("Denoiser inactive") != std::string::npos);
    assert(text.find("Active denoiser:") == std::string::npos);
    assert(text.find("Light sampling inactive") != std::string::npos);
    check_disabled_combo(light_sampling);
    activate(stabilize);
    assert(s.rt_stable_reflections);
    assert(text.find("Active light sampling:") == std::string::npos);
#ifndef BB_PT_PUBLIC
    assert(s.rt_light_sampling == LightSampling::Adaptive);

    // An existing RT scene can still be inspected with path tracing off.
    text = tab("Debug");
    const bool fog_before_pt_off_check = s.rt_fog;
    s.rt_fog = true;
    activate(smooth_fog);
    activate(smooth_fog_rows);
    assert(!s.rt_debug_smooth_fog_surfaces && !s.rt_debug_smooth_fog_rows);
    s.rt_fog = fog_before_pt_off_check;
    activate(water_tint_fade);
    assert(!s.rt_water_original_tint_fade);
    s.rt_water_original_tint_fade = true;
    assert(text.find(std::string("[ ] ") + lean_fog) != std::string::npos);
    assert(s.rt_debug_lean_fog);
    s.rt_debug_lean_fog = false;
    activate(lean_fog);
    assert(!s.rt_debug_lean_fog);
    check_disabled_combo(path_view);
    check_disabled_combo(lamp_grid);
    const int lamp_rays_before_pt_off_check = s.rt_lamp_rays;
    s.rt_lamp_rays = 1;
    check_disabled_combo(indirect_lamp_candidates);
    s.rt_lamp_rays = lamp_rays_before_pt_off_check;
    assert(s.rt_debug_indirect_lamp_candidates == BbSettings::Values::CacheOnlyLampCandidates);
    assert(s.rt_debug_lamp_grid == 0);
    s.rt_lamp_core_characters = true;
    activate(combined_lamp_core);
    assert(!s.rt_debug_combined_lamp_core);
    s.rt_lamp_core_characters = saved_lamp_core_characters;
    s.rt_debug_indirect_strength = 0.5f;
    Frame();
    activate(reset_indirect);
    assert(s.rt_debug_indirect_strength == 0.5f);
    s.ResetIndirectLighting();
    s.rt_path_restart = false;
    activate(gain_map);
    activate("Restart lighting");
    s.rt_precise_ray_origins = true;
    activate(selective_origins);
    s.rt_precise_ray_origins = saved_precise_ray_origins;
    assert(!s.rt_debug_selective_origins);
    assert(!s.rt_debug_local_exposure_map && !s.rt_path_restart && s.rt_path_view == 0);
    const auto toggle_scene_debug = [&] {
        for (const char* label : {rt_geometry, baked_light, baked_reflections, measure_baked}) {
            activate(label);
        }
    };
    const auto check_scene_debug = [&](bool enabled) {
        assert(s.debug_view == (enabled ? BbSettings::DebugRtDepth : BbSettings::DebugNone));
        assert(s.rt_hide_baked_diffuse == enabled);
        assert(s.rt_hide_baked_specular == enabled);
        assert(s.rt_measure_baked == enabled);
    };
    check_scene_debug(false);
    s.startup_rt_shadows = false;
    Frame();
    toggle_scene_debug();
    check_scene_debug(false);
    s.startup_rt_shadows = true;
    Frame();
    toggle_scene_debug();
    check_scene_debug(true);
    toggle_scene_debug();
    check_scene_debug(false);
#endif
    text = tab("Graphics");
    assert(text.find("Path tracing replaces the game's ambient occlusion.") == std::string::npos);
    assert(text.find("[x] Ambient occlusion (SSAO)") != std::string::npos);
    assert(ssao_saved);
    activate(ssao_label);
    assert(!ssao_saved);
    activate(ssao_label);
    assert(ssao_saved);
    tab("Post-processing");
    for (const char* label : {eye, local_exposure, glare}) {
        activate(label);
    }
    check_disabled_combo("Style");
    tab("Path tracing");
    check_disabled_combo("Denoiser");
    for (const char* label : {player_light, fill_lights, foliage, leaf_light, solid_leaves}) {
        activate(label);
    }
    assert(s.rt_player_light_off && s.rt_fill_lights_off);
    assert(s.rt_foliage && s.rt_leaf_light && s.rt_foliage_solid);
    assert(s.rt_gi_eye && s.rt_eye_local && s.rt_glare && !s.rt_keep_game_fog);
    check_disabled_combo("PT Quality");
    check_disabled_combo(foliage_classification);
    assert(s.rt_manual_static_foliage);
    activate(pt_water);
    tab(fog_tab);
    check_disabled_combo(fog_quality);
    activate(keep_game_fog);
    activate(still_updates);
    activate(offscreen_updates);
    activate(pair_layers);
    activate(parallel_filter);
    assert(!s.rt_keep_game_fog && !s.rt_fog_rest && s.rt_fog_slow_offscreen &&
           s.rt_fog_pair_near_layers && s.rt_fog_parallel_filter);
    tab("Path tracing");
    assert(!s.rt_water);
    assert(s.rt_fog_quality == 1);
    activate("Path tracing (RT)");
    assert(s.rt_path && s.rt_shadows);
    activate("Path tracing (RT)");
    assert(!s.rt_path && !s.rt_shadows);
    std::puts("PT overlay presets, editor visibility, Custom settings and lighting switch PASS");
    tab("Graphics");
    const ImGuiID settings = window->GetID("FSR 4.1 Settings##FSR41SettingsButton");
    const ImGuiID cache = window->GetID("Motion-vector cache (experimental)");
    auto& g = *ImGui::GetCurrentContext();
    for (int other : {BbSettings::UpscalerFsr3, BbSettings::UpscalerTaa, BbSettings::UpscalerOff}) {
        s.upscaler = other;
        Frame(settings, window);
        assert(g.OpenPopupStack.empty());
    }
    s.upscaler = BbSettings::UpscalerFsr411;
    auto dialog = [&]() {
        Frame(settings, window);
        Frame();
        assert(!g.OpenPopupStack.empty() && g.OpenPopupStack.back().Window);
        return g.OpenPopupStack.back().Window;
    };
    auto* popup = dialog();
    text = Frame();
    assert(text.find("FSR 4.1.2") != std::string::npos && text.find("FSR 4.1.1") != std::string::npos);
    assert(text.find("(i)") != std::string::npos);
    for (const auto& route : BbOverlay::Fsr41Routes) {
        const std::string label=std::string(route.method)+"###"+route.title;
        Frame(ImHashStr(label.c_str(), 0, popup->GetID("FSR41Methods")), popup);
        assert(s.upscaler == route.version && s.fsr411_backend == route.backend);
        assert(!BbSettings::FsrSettingsNeedRestart());
        BbSettings::Save();
        BbSettings::Load();
        assert(s.upscaler == route.version && s.fsr411_backend == route.backend);
        assert(s.ActiveFsr411Backend() == route.backend);
    }
    // Hardware, software and file statuses are distinct; unavailable choices
    // cannot overwrite the user's saved working version/method.
    s.fsr41_backend_supported[1][0] = false;
    s.fsr41_status[1][0] = 1;
    s.fsr41_backend_supported[1][1] = false;
    s.fsr41_status[1][1] = 3;
    s.fsr41_backend_supported[0][0] = false;
    s.fsr41_status[0][0] = 4;
    Frame(ImHashStr("AMD Vulkan###FSR 4.1.2 - AMD Vulkan", 0, popup->GetID("FSR41Methods")), popup);
    assert(s.upscaler == BbSettings::UpscalerFsr411 && s.fsr411_backend == BbSettings::Fsr411Vulkan);
    text = Frame();
    assert(text.find("GPU not supported") != std::string::npos);
    assert(text.find("Driver support missing") != std::string::npos);
    assert(text.find("Files missing") != std::string::npos);
    // Help on an unavailable method remains keyboard-accessible and read-only.
    const auto& unavailable = BbOverlay::Fsr41Routes[0];
    g.NavWindow = popup;
    g.NavId = ImHashStr("(i)", 0, ImHashStr(unavailable.title, 0, popup->GetID("FSR41Methods")));
    text = Frame();
    assert(text.find(Fsr41Ui::Text(unavailable.hint)) != std::string::npos);
    assert(s.upscaler == BbSettings::UpscalerFsr411 && s.fsr411_backend == BbSettings::Fsr411Vulkan);
    g.NavId = 0;
    Frame(popup->GetID("Close"), popup);
    // All 13 languages use the same generated catalog as the launcher.
    for (int language = 0; language < 13; ++language) {
        _putenv_s("BB_UI_LANGUAGE", Fsr41Ui::languages[language]);
        const std::string button = std::string(Fsr41Ui::Text(Fsr41Ui::Settings))+"##FSR41SettingsButton";
        Frame(window->GetID(button.c_str()), window);
        Frame();
        popup = g.OpenPopupStack.back().Window;
        text = Frame();
        assert(text.find(Fsr41Ui::Text(Fsr41Ui::Files)) != std::string::npos);
        assert(text.find(Fsr41Ui::Text(Fsr41Ui::Driver)) != std::string::npos);
        const int kept_version = s.upscaler, kept_backend = s.fsr411_backend;
        for (const auto& route : BbOverlay::Fsr41Routes) {
            g.NavWindow = popup;
            g.NavId = ImHashStr("(i)", 0, ImHashStr(route.title, 0, popup->GetID("FSR41Methods")));
            text = Frame();
            assert(text.find(Fsr41Ui::Text(route.hint)) != std::string::npos);
            assert(s.upscaler == kept_version && s.fsr411_backend == kept_backend);
        }
        g.NavId = 0;
        Frame(popup->GetID(Fsr41Ui::Text(Fsr41Ui::Close)), popup);
    }
    _putenv_s("BB_UI_LANGUAGE", "en");
    for (auto& version : s.fsr41_backend_supported) for (auto& support : version) support = true;
    s.upscaler = BbSettings::UpscalerFsr3;
    Frame(window->GetID("Upscaler"), window);
    Frame();
    popup = g.OpenPopupStack.back().Window;
    Frame(popup->GetID("FSR 4.1 (experimental)"), popup);
    assert(s.upscaler == BbSettings::UpscalerFsr411 && s.fsr411_backend == BbSettings::Fsr411Vulkan);
    // A fresh remembered preference uses the primary Vulkan provider.
    s.upscaler = BbSettings::UpscalerFsr3;
    s.fsr41_version = BbSettings::UpscalerFsr412;
    BbSettings::Save(); BbSettings::Load();
    assert(s.fsr41_version == BbSettings::UpscalerFsr412);
    Frame(window->GetID("Upscaler"), window); Frame();
    popup = g.OpenPopupStack.back().Window;
    Frame(popup->GetID("FSR 4.1 (experimental)"), popup);
    assert(s.upscaler == BbSettings::UpscalerFsr412 && s.fsr411_backend == BbSettings::Fsr411Vulkan);
    Frame(cache, window);
    assert(s.object_motion_cache);
    assert(BbSettings::FsrSettingsNeedRestart());
    text = Frame();
    assert(text.find("Apply and restart") != std::string::npos);
    Frame(settings_window->GetID("Apply and restart"), settings_window);
    assert(restarts == 1);
    BbSettings::Load();
    assert(s.object_motion_cache && s.upscaler == BbSettings::UpscalerFsr412);
    assert(!BbSettings::FsrSettingsNeedRestart());
    // Saved ML-FG selection remains visible while the session runs its FSR 3.1 fallback.
    BbSettings::SelectFrameGen(BbSettings::FrameGenFsr401);
    BbSettings::FrameGenFailure(BbSettings::FrameGenFsr401, "ML-FG file missing: test.dll");
    text = Frame();
    assert(text.find("ML-FG file missing: test.dll") != std::string::npos);
    assert(text.find("FSR 3.1 FG active") != std::string::npos);
    assert(s.frame_gen == BbSettings::FrameGenFsr401);
    s.frame_gen_hdr = true;
    text = Frame();
    assert(text.find("ML-FG paused: HDR output.") != std::string::npos);
    assert(text.find("FSR 3.1 FG active") == std::string::npos);
    BbSettings::Save();
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenFsr401 && !s.frame_gen_hdr);
    BbOverlay::SetOpen(false);
    ImGui::DestroyContext();
    std::remove(path.c_str());
    std::puts("Overlay widgets: method selection, cache gating, save and restart activation PASS");
}
