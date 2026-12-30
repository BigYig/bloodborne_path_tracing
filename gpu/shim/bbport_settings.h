// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: user settings changed at run time from the in-game menu (bbport_overlay.h) and kept
// in bbport.ini (BB_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once

#include "bbport_post.h"

#include <algorithm>
#include <array>
#include <atomic>
#ifndef BB_PT_PUBLIC
#include <cstdlib>
#endif

namespace BbSettings {

/// Global fog grid levels, from Coarse to Ultra. Area settings control the fog's appearance.
inline constexpr int FogQualityCount = 5;

/// RT reflection rays per half-resolution cell by gloss tier (rt_bounce.comp ReflectTier;
/// docs/RT_SHADOWS.md, "Reflection rays by gloss"), derived from Reflection rays
/// (`rt_reflect_rays`, 1-ReflectRaysMax). The glossiest surfaces trace that many, mid-gloss ones
/// half as many, rough ones one fewer than that, each at least 1. Rough surfaces cover most of
/// the screen and reflect faintly (the final pass scales them by gloss^2), so their rays cost
/// the most and show the least.
inline constexpr int ReflectRaysMax = 8;
struct ReflectRayTiers {
    int rough, mid, glossy;
};
constexpr ReflectRayTiers ReflectRaysByTier(int glossy, bool extra_rough = false) {
    glossy = std::clamp(glossy, 1, ReflectRaysMax);
    const int mid = std::max(glossy / 2, 1);
    const int rough = std::max(mid - 1, 1);
    // Give each lower tier one extra ray without exceeding the glossy budget.
    const int extra = extra_rough ? 1 : 0;
    return {std::min(rough + extra, glossy), std::min(mid + extra, glossy), glossy};
}

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerFsr412 = 6, UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411 || upscaler == UpscalerFsr412;
}
/// Every FSR 4.1 provider delegates RCAS to the host, independently of other providers.
inline bool UsesHostSharpen(int upscaler, bool active) {
    return active && (upscaler == UpscalerFsr411 || upscaler == UpscalerFsr412);
}
enum class PtQuality { Low, Med, High, Ultra, Custom };
// Keep the airflow width in metres consistent across the menu, saved settings and renderer.
constexpr int FogPhysicsMin = 16, FogPhysicsMax = 32;
enum class LightSampling { Standard, R2, Adaptive, RestirGi, Probabilistic };
inline constexpr LightSampling DefaultLightSampling = LightSampling::Probabilistic;
constexpr const char* LightSamplingName(LightSampling mode) {
    switch (mode) {
    case LightSampling::Standard: return "Standard";
#ifdef BB_PT_PUBLIC
    case LightSampling::R2:
    case LightSampling::Adaptive:
    case LightSampling::RestirGi: return "Standard";
#else
    case LightSampling::R2: return "R2";
    case LightSampling::Adaptive: return "Adaptive";
    case LightSampling::RestirGi: return "ReSTIR GI";
#endif
    case LightSampling::Probabilistic: return "Probabilistic";
    }
    return "Standard";
}
#ifndef BB_PT_PUBLIC
// The previous frame mixes light sources and would feed an adjusted output back into its input.
constexpr bool AllowsDiffusePicture(float strength, float sun, float lamp) {
    return strength == 1.0f && sun == 1.0f && lamp == 1.0f;
}
#endif
/// What filtered the last frame. A skipped RR dispatch can leave raw lighting for one frame.
enum class ActiveDenoiser { Inactive, BuiltIn, RayReconstruction, Unfiltered, Nrd };
constexpr ActiveDenoiser FrameDenoiser(bool traced, bool raw_light, bool rr_evaluated,
                                      bool nrd_evaluated = false) {
    if (!traced) return ActiveDenoiser::Inactive;
    if (raw_light) return rr_evaluated ? ActiveDenoiser::RayReconstruction : ActiveDenoiser::Unfiltered;
    return nrd_evaluated ? ActiveDenoiser::Nrd : ActiveDenoiser::BuiltIn;
}

enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
/// DebugRtDepth: RT hit distance against the scene depth (docs/RT_SHADOWS.md, "7.4 Debug view").
enum DebugView : int {
    DebugNone = 0,
    DebugReactive = 1,
    DebugMotion = 2,
    DebugRtDepth = 3,
    DebugViewCount
};
/// Frame generation (vk_frame_generation.h): frames generated between two of the game's.
enum FrameGen : int { FrameGenOff = 0, FrameGenFsr3 = 1, FrameGenDlss = 2, FrameGenFsr401 = 3,
                      FrameGenFsr402 = 4, FrameGenCount };
inline bool IsMlFrameGen(int provider) {
    return provider == FrameGenFsr401 || provider == FrameGenFsr402;
}
enum Fsr411Backend : int { Fsr411Vulkan = 0, Fsr411Dx12 = 1 };
inline constexpr bool WindowsAutoExposureFixed(int upscaler, int backend) {
    return upscaler == UpscalerFsr412 ||
        (upscaler == UpscalerFsr411 && backend == Fsr411Dx12);
}

/// Game effects switched by the community patches at start (patches.py EFFECTS): ini key,
/// menu label, default (the game's own behaviour).
struct Effect {
    const char* key;
    const char* label;
    bool default_on;
};
inline constexpr Effect Effects[] = {
    {"effect_chromatic_aberration", "Chromatic aberration", true},
    {"effect_dof", "Depth of field (DoF)", true},
    {"effect_motion_blur", "Motion blur", true},
    {"effect_ssao", "Ambient occlusion (SSAO)", true},
    {"effect_game_aa", "Game anti-aliasing", true},
    {"effect_dynamic_shadows", "Dynamic shadows", true},
    {"effect_ssr", "Screen-space reflections (SSR)", false},
    {"skip_intro", "Skip intro logos and movie", false},
    {"debug_camera", "Free camera (Cross + L3)", false},
    {"debug_menu", "Debug menu (requires font files)", false},
    {"cheat_no_death", "Cheat: never die (minimum 1 HP)", false},
    {"cheat_stealth", "Cheat: enemies cannot see you", false},
    {"cheat_silent", "Cheat: enemies cannot hear you", false},
    {"cheat_rally_no_decay", "Cheat: Rally never decays", false},
    {"cheat_enemy_control", "Cheat: control targeted enemy (R3 / L3)", false},
    {"tweak_no_rally", "Disable Rally (health recovery)", false},
    {"tweak_camera_distance", "Increase camera distance", false},
    {"tweak_no_camera_rotation", "Disable automatic camera rotation", false},
    {"tweak_easy_run", "Run with less stick tilt", false},
    {"tweak_ragdoll", "Dark Souls-style ragdoll physics", false},
    {"tweak_circle_confirm", "Japanese/Asian buttons (Circle confirms)", false},
    {"quit_to_desktop", "Quit to Desktop in the title and System menus", true},
    {"pc_menu", "PC Settings in the System menu", true},
    {"rebirth", "Rebirth at the Doll (5 Insight)", true},
    {"steady_cloth", "Cloth as on PS4 (30 FPS)", true},
};
inline constexpr int EffectCount = int(sizeof(Effects) / sizeof(Effects[0]));
/// Output resolutions: the upscaler's output and the UI host targets. The 16:9 ones change
/// live; the ultrawide ones need the startup patch (patches.py ultrawide_writes, run.py).
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840, 2560, 3440, 3840, 5120, 3840, 5120};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160, 1080, 1440, 1600, 2160, 1080, 1440};
inline constexpr int OutputCount = 10;
inline constexpr int OutputDefault = 1; ///< 1920x1080, the game's own size
/// Wider than 16:9: camera and HUD patched at startup.
inline bool Ultrawide(int output) {
    return OutputWidths[output] * 9 > OutputHeights[output] * 16;
}

/// Button prompts (bbport_prompts.cpp): the game's icons switch with the device in use, or stay.
enum Prompts : int {
    PromptsAuto = 0, PromptsPlayStation = 1, PromptsKeyboard = 2, PromptsXbox = 3, PromptsSwitch = 4, PromptsCount
};

/// Frame rate mode (patches.py FPS_PRESETS, bbport.ini fps_mode): the community patches applied
/// at start. The launcher and the PC Settings page share it.
/// Maximum sprite textures under the cursor that the menu lists (Values::rt_sprite_probe_*).
inline constexpr int ProbedSpritesMost = 8;
/// How a sprite texture is marked (RtSpriteMarks::Kind; Values::rt_sprite_probe_kind).
/// SpriteLight: a texture-wide light source mark (RtSpriteMarks::Light).
enum SpriteKind : int {
    SpriteUnmarked = 0, SpriteMist = 1, SpriteRelit = 2, SpriteHint = 3, SpriteLight = 4,
    SpriteLit = 5, SpriteKept = 6
};
/// Maximum lit and kept marks, each (RtSpriteMarks::MostPlain).
inline constexpr int SpritePlainMost = 64;
/// Maximum light source marks (RtSpriteMarks::MostLights).
inline constexpr int SpriteLightsMost = 32;
/// Requests from the sprite marks menu (Values::rt_sprite_mark_action) on the texture in
/// Values::rt_sprite_mark_target.
enum SpriteAction : int {
    SpriteActionNone = 0,
    SpriteActionMist,       ///< mark it mist
    SpriteActionRelit,      ///< mark it relit
    SpriteActionUnmark,     ///< take its mark away
    SpriteActionAmount,     ///< a mist mark's fog amount, live
    SpriteActionAmountSave, ///< the same, and saved
    SpriteActionHint,       ///< mark it a mist hint
    SpriteActionBursts,     ///< its bursts punch the fog (independent of the kinds above)
    SpriteActionBurstsOff,  ///< its bursts no longer punch the fog
    SpriteActionLight,         ///< mark it a light source, texture-wide
    SpriteActionLightPlace,    ///< mark the fire under the probe a light source
    SpriteActionLightPlaceOff, ///< remove the place mark under the probe
    // For the next three the target is a light source mark's id, not a texture.
    SpriteActionLightRemove,   ///< remove the mark
    SpriteActionLightEdit,     ///< apply Values::rt_sprite_light_edit
    SpriteActionLightEditSave, ///< apply it and save
    SpriteActionLit,           ///< mark the texture lit (the light alone, no fog)
    SpriteActionKept,          ///< mark it kept as the game draws it
    SpriteActionHide,          ///< hide every sprite or additive overlay with the texture
    SpriteActionShow,          ///< restore the texture's visibility
};
/// Maximum textures with recent bursts that the menu lists (Values::rt_sprite_lately_*;
/// RtSpriteBursts::LatelyMost).
inline constexpr int SpriteBurstsListed = 12;
/// A mesh mark's values (RtMeshMarks), as Values::rt_mark_values holds them. Tinted window: its
/// light and diffusion sliders, then its own light (RtMeshMarks::Shine): on, intensity, reach
/// (m), colour, the beam's heading, downward tilt and spread (degrees), sides (1, 2 or 4),
/// and whether to force its direction.
/// Point light: intensity, reach (m), colour. Cloth: the light it lets through and its sheen.
enum MarkValue : int {
    MarkWindowLight,
    MarkWindowDiffusion,
    ShineOn,
    ShineIntensity,
    ShineReach,
    ShineR,
    ShineG,
    ShineB,
    ShineHeading,
    ShineTilt,
    ShineSpread,
    ShineSides,
    ShineForceDirection,
    MarkPointIntensity,
    MarkPointReach,
    MarkPointR,
    MarkPointG,
    MarkPointB,
    MarkClothThrough,
    MarkClothSheen,
    MarkValues,
};
/// Defaults for values a mark does not state (a point light's colour is RtMeshMarks::CandleTint).
inline constexpr std::array<float, MarkValues> MarkDefaults{
    1.0f, 1.0f, 0.0f, 4.0f, 30.0f, 1.0f, 1.0f, 1.0f, 0.0f,
    20.0f, 3.0f, 1.0f, 0.0f, 1.0f, 2.0f, 1.0f, 0.56f, 0.36f, 0.3f, 0.3f};
/// Requests from the Game lamps menu on the selected lamp (bits of Values::rt_lamp_action).
enum LampAction : int {
    LampActionLive = 1,   ///< apply the sliders to its edit (creating one if it has none)
    LampActionSave = 2,   ///< write the edits to the file
    LampActionAlike = 4,  ///< apply the sliders to every lamp like it
    LampActionRemove = 8, ///< remove its edit: back to the game's light
    LampActionOwn = 16,   ///< take it out of a shared edit into one of its own
};
enum FpsMode : int { Fps30 = 0, Fps60 = 1, Fps90 = 2, FpsUncap = 3, FpsModeCount };
inline constexpr const char* FpsModeNames[FpsModeCount] = {"30", "60", "90", "uncap"};
/// Frame cap of the unlocked mode (bbport.ini frame_cap, BB_FPS_LIMIT): -1 the port's own (the
/// display refresh, at most 120), 0 none. Applied at start.
inline constexpr int FrameCapAuto = -1;
inline constexpr int FrameCaps[] = {FrameCapAuto, 60, 90, 120, 144, 165, 240, 0};
inline constexpr int FrameCapCount = int(sizeof(FrameCaps) / sizeof(FrameCaps[0]));

/// Field of view (fov.py): the game's camera has 43 degrees.
inline constexpr int FovDefault = 43, FovMin = 30, FovMax = 90;

/// The volumetric fog's look: the values an area may set for itself (docs/RT_SHADOWS.md,
/// "Per-area settings"). RtAreaFog keeps them in rt_areas.txt next to the settings, under the
/// ini's key names. The ini's values are the defaults; an area lists only the keys that differ.
/// The fog switch and debug view stay global. RtTuning sets quality and shadow rays.
namespace FogLook {
enum Key : int {
    Density,     ///< rt_fog_density (1/m, everywhere)
    PuffDensity, ///< rt_fog_puff_density (1/m where the marked mist sprites are)
    Height,      ///< rt_fog_height (m)
    Wind,        ///< rt_fog_wind (m/s)
    Forward,     ///< rt_fog_forward (Henyey-Greenstein g)
    Ambient,     ///< rt_fog_ambient
    Moon,        ///< rt_fog_sun
    Lamps,       ///< rt_fog_lamps
    ColourR,     ///< rt_fog_colour: one line of three in the files
    ColourG,
    ColourB,
    SmokeAmount, ///< rt_fog_smoke_amount (relit smoke's own fog, times its opacity; 0: none)
    WindowBeam,  ///< rt_fog_window_beam (scales a tinted window's beam in the fog)
    ShapeFill,   ///< rt_fog_shape_fill (inverse of the sprite opacity per m that makes full fog)
    MistHeight,  ///< rt_fog_mist_height (m over the mist's bottom; 0: no limit)
    GameFog,     ///< rt_fog_game (times the game's own distance and height fog; 0: none)
    Distance,    ///< rt_fog_distance (m: how far the froxel fog reaches)
    FarDensity,  ///< rt_fog_far_density (1/m: the far haze; 0: none)
    FarStart,    ///< rt_fog_far_start (m from the camera the far haze begins)
    FarHeight,   ///< rt_fog_far_height (m over its floor the far haze thins by e; 0: no limit)
    FarMax,      ///< rt_fog_far_max (0-1: maximum share of the picture the far haze replaces)
    FarSky,      ///< rt_fog_far_sky (scales the sky's light in the far haze)
    FarSun,      ///< rt_fog_far_sun (scales the sun's or moon's light in the far haze)
    FarLights,   ///< rt_fog_far_lights (scales the long distance lights' glow in the far haze)
    FarColourR,  ///< rt_fog_far_colour: one line of three in the files
    FarColourG,
    FarColourB,
    WindFollow,  ///< rt_fog_wind_follow (scales the game's wind, as its mist and smoke show it)
    Detail,      ///< rt_fog_detail (0-1: the fog gathered into smoke-like wisps)
    WispStyle,   ///< rt_fog_wisp_style (0 soft, 1 swirled, 2 curled: FogSmoke's bend and noise)
    MistDetail,  ///< rt_fog_mist_detail (0-1: the marked sprites' mist gathered into wisps)
    MistDetailSize, ///< rt_fog_mist_detail_size (m: those wisps' widest bodies)
    Worley,      ///< rt_fog_worley (0 / 1: the wisps as billows, Worley noise)
    Stringy,     ///< rt_fog_stringy (0-1: the wisps drawn out into thin strands)
    LevelDensity, ///< rt_fog_level_density (1/m: the ground mist the hint sprites feed; 0: none)
    LevelReach,  ///< rt_fog_level_reach (m: how far that mist flows before it has thinned away)
    LevelHeight, ///< rt_fog_level_height (m: how deep that mist lies where it is fed)
    LevelOffset, ///< rt_fog_level_offset (m: the level over, or under, the sprites' centres)
    LevelWind,   ///< rt_fog_level_wind (scales how hard the game's wind pushes the ground mist)
    LevelDense,  ///< rt_fog_level_dense (at most this many times denser where that mist gathers)
    ForwardShare, ///< rt_fog_forward_share (0-1: the share of the scattering that glows toward
                  ///< lights; the rest scatters evenly)
    BeamDust,     ///< rt_fog_beam_dust (1/m: fine dust that only the window lights' beams light)
    FarFloorOn,   ///< rt_fog_far_floor_on (0 / 1: the far haze's floor is a world height)
    FarFloor,     ///< rt_fog_far_floor (m: that world height; the haze is whole at it and below)
    FarOverSky,   ///< rt_fog_far_over_sky (0-1: the share of the far haze laid over the sky)
    Count
};
/// The keys as bits (the keys an area sets for itself, the keys the menu edited).
using Mask = unsigned long long;
constexpr Mask Bit(int key) {
    return Mask(1) << key;
}
/// Keys that hold a place in one area's world: never made the defaults of the others.
constexpr Mask Placed = Bit(FarFloorOn) | Bit(FarFloor);
/// Of those, the places themselves: the same at every time of day, so saved for the area.
constexpr Mask PlacedValues = Bit(FarFloor);
struct Field {
    const char* key;    ///< the ini's name; nullptr: a further component of the previous key
    float min, max;     ///< the value's range
    int components = 1; ///< values on the key's line (3: a colour)
    bool whole = false; ///< an integer (a choice or an on/off)
};
/// By Key: the ini name, range and shape of each value.
extern const Field Fields[Count];
using Values = std::array<float, Count>;
} // namespace FogLook

struct Values {
    std::atomic<int> upscaler{UpscalerFsr3};
    /// Session state only. Save() always writes the user's upscaler choice.
    std::atomic<int> fsr4_fallback_source{-1};
    std::atomic<unsigned> upscaler_request{0};
    bool UpscalerFallbackActive() const {
        const int selected = upscaler.load();
        return IsFsr4(selected) && fsr4_fallback_source.load() == selected;
    }
    int ActiveUpscaler() const {
        return UpscalerFallbackActive() ? UpscalerFsr3 : upscaler.load();
    }
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    PostSettings post;
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    /// Shared launcher/overlay preference; the renderer applies it at a frame boundary.
    std::atomic<int> fsr411_backend{Fsr411Vulkan};
    std::atomic<int> fsr41_version{UpscalerFsr412};
    std::atomic<int> active_fsr411_backend{Fsr411Vulkan};
    int ActiveFsr411Backend() const { return active_fsr411_backend.load(); }
    std::atomic<bool> fsr41_backend_supported[2][2]{};
    /// FSR41 UI status codes shared with the launcher (bbport_fsr41.py).
    std::atomic<int> fsr41_status[2][2]{{5, 5}, {5, 5}};
    bool FsrMethodSupported(int version, int method) const {
        return fsr41_backend_supported[version == UpscalerFsr412][method].load();
    }
    std::atomic<const char*> fsr4_method_problem{nullptr};
    std::atomic<bool> object_motion_cache{false};
    /// UI visibility only; saved compatibility selections remain visible.
    std::atomic<bool> fsr_compatibility_options{false};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    /// Diagnostics: the mouse cursor over the frame while the menu is open (0-1, its last
    /// position outside the menu window; < 0: never), the pixel the RT probes look at.
    std::atomic<float> probe_u{-1.0f}, probe_v{-1.0f};
    /// The FPS overlay's readouts, one toggle each (bbport.ini: show_fps, show_frame_times,
    /// show_latency, show_vram, show_gpu, show_cpu, show_ram, show_fps_graph).
    std::atomic<bool> show_fps{false};
    std::atomic<bool> show_frame_times{false};
    std::atomic<bool> show_latency{false}; ///< render latency (vk_low_latency.cpp), not frame time
    /// The counter's values green / amber / red by how they stand (bbport.ini counter_colors=1),
    /// or all in plain grey (0).
    std::atomic<bool> counter_colors{true};
    std::atomic<bool> show_vram{false};
    std::atomic<bool> show_gpu{false};
    std::atomic<bool> show_cpu{false};
    std::atomic<bool> show_ram{false};
    std::atomic<bool> show_fps_graph{false};
    /// Silence the game while its window does not have focus (bbgpu_audio_muted).
    std::atomic<bool> mute_unfocused{false};
    /// Keyboard and mouse button prompts: with the device in use (auto), or always one kind.
    std::atomic<int> button_prompts{PromptsAuto};
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    /// Applied at start (patches.py); the menu shows when a restart is needed.
    std::atomic<bool> effects[EffectCount]{};
    std::atomic<int> model_lod{0}; ///< -2 highest .. 2 lowest, 0 the game's
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    /// Ultrawide outputs: the HUD's corner groups, 0 centred in 16:9 .. 100 at the screen edges
    /// (hud_layout.py at start).
    std::atomic<int> hud_position{100};
    /// Sharp UI: menus and HUD drawn at the output's size (patches.py ui_viewport at start). Set in
    /// the launcher; kept here so the menu's Save does not drop it.
    std::atomic<bool> sharp_ui{false};
    /// Vertical field of view in degrees, 43 the game's (run.py, fov.py at start).
    std::atomic<int> fov{FovDefault};
    /// FpsMode and frame cap (run.py at start; the launcher passes the same).
    std::atomic<int> fps_mode{FpsUncap};
    std::atomic<int> frame_cap{FrameCapAuto};
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    std::atomic<const char*> fsr411_problem{nullptr};
    /// Linux: FSR 4.1.2 as the replay of a set recorded from AMD's SDK 2.4 DLL (fsr4_412), or why
    /// not. Windows uses AMD's own 4.1.2 providers (fsr41_backend_supported) instead.
    std::atomic<bool> fsr412_replay_supported{false};
    std::atomic<const char*> fsr412_problem{nullptr};
    /// DLSS (bbport_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};
    /// The ray tracing scene (docs/RT_SHADOWS.md), opt-in; the key's name is historical. The
    /// menu's "Path tracing (RT)" switch (and F10) sets it together with rt_path. It is saved on
    /// once path tracing has been on, so the scene is prepared at game start and the switch
    /// works live. rt_supported/rt_problem: whether the device has ray query, or why not (null
    /// before the device exists).
    std::atomic<bool> rt_shadows{false};
    /// Alpha-tested meshes (foliage, hair, capes) in RT rays, cut out by their texture's alpha
    /// test. Live.
    std::atomic<bool> rt_foliage{true};
    /// Use mesh marks to classify static foliage. Saved, live, and independent of quality.
    std::atomic<bool> rt_manual_static_foliage{false};
    /// Light through leaves in path tracing (docs/RT_SHADOWS.md, "Leaves in path tracing"):
    /// Every light passes through leaves, dimmed and tinted by them, and backlit leaves glow.
    /// Needs rt_foliage. Saved, live.
    std::atomic<bool> rt_leaf_light{true};
    /// rt_foliage_solid (docs/RT_SHADOWS.md, "Solid leaves for bounced light"): bounce rays stop
    /// at the first leaf card instead of testing its cut-out. Faster, with more shade under
    /// trees. Needs rt_foliage. Saved, live.
    std::atomic<bool> rt_foliage_solid{false};
    /// Mesh marks (docs/RT_SHADOWS.md, "Mesh marks"); RtMeshMarks keeps them in
    /// rt_mesh_marks.txt next to the settings. The picked mesh (RtFoliage's probe at the cursor
    /// or the right-clicked spot; -1: none): its triangles, size (m), kind (0 solid, 1 cut-out),
    /// mark bits (RtMeshMarks), automatic foliage votes (foliage, samples), the leaf shape rule's
    /// verdict on a cut-out (0 not measured, 1 leaf-like, 2 a sheet) and its typical triangle
    /// (m^2). Then the menu's kind (RtMeshMarks::Kinds), scope (0 this mesh, 1 every copy of its
    /// model) and request (1 add, 2 remove; RtMeshMarks clears it), and the number of marks.
    std::atomic<int> rt_probe_entry{-1}, rt_probe_entry_tris{0}, rt_probe_entry_kind{0},
        rt_probe_entry_marks{0}, rt_probe_entry_votes{0}, rt_probe_entry_samples{0},
        rt_probe_entry_shape{0};
    std::atomic<float> rt_probe_entry_size{0.0f}, rt_probe_entry_triangle{0.0f};
    std::atomic<int> rt_mark_kind{0}, rt_mark_scope{1}, rt_mark_action{0}, rt_mark_count{0};
    // The menu chooses which layer to edit. The renderer publishes the layer and context
    // for the displayed values, so requests for an earlier selection can be discarded.
    std::atomic<bool> rt_mark_local{false}, rt_probe_entry_local{false};
    std::atomic<int> rt_mark_area{0}, rt_mark_time{-1}, rt_mark_request_stamp{-1};
    std::atomic<int> rt_probe_entry_active_marks{0}, rt_probe_entry_local_models{0},
        rt_probe_entry_local_placements{0};
    /// Temporarily reveal meshes marked Hide mesh so they can be picked and edited. Unsaved.
    std::atomic<bool> rt_show_hidden_meshes{false};
    /// Mark values, indexed by MarkValue. rt_mark_values: the menu's sliders (on an unmarked
    /// mesh, the next mark's); rt_mark_values_action puts them on the picked mesh's mark (bit 1
    /// live, bit 2 save the file; RtMeshMarks::Record). rt_probe_entry_values: the values the
    /// picked mesh's marks give it, for mesh rt_probe_entry_values_of at
    /// rt_probe_entry_values_stamp, which changes with the edit target so the menu reloads
    /// them. rt_probe_entry_own: a bit per value the mesh's own mark states (the rest
    /// come from its model's); rt_probe_entry_model_marks: the kinds a mark on its model gives it.
    std::atomic<float> rt_mark_values[MarkValues]{1.0f, 1.0f, 0.0f, 4.0f,  30.0f, 1.0f,
                                                  1.0f, 1.0f, 0.0f, 20.0f, 3.0f,  1.0f,
                                                  0.0f, 1.0f, 2.0f, 1.0f, 0.56f, 0.36f,
                                                  0.3f, 0.3f};
    std::atomic<float> rt_probe_entry_values[MarkValues]{};
    std::atomic<int> rt_mark_values_action{0}, rt_probe_entry_values_of{-1},
        rt_probe_entry_values_stamp{0}, rt_probe_entry_own{0}, rt_probe_entry_model_marks{0};
    /// Where the camera's ray meets the picked mesh (RtFoliage's probe; world m) and the camera
    /// it was seen from; rt_probe_hit_valid 0: no point. Placed lights go there.
    std::atomic<int> rt_probe_hit_valid{0};
    std::atomic<float> rt_probe_hit[3]{}, rt_probe_eye[3]{};
    /// The surface's normal there (world, unit, turned toward the camera; from the depth
    /// around the probed pixel): an area light placed there faces out of it. 0 0 0: none (the
    /// sky, or the pick met a mesh in front of the drawn surface).
    std::atomic<float> rt_probe_normal[3]{};
    /// The traced camera's position (world m; set by RtBounce each traced frame), for the
    /// menu's "Face me" on an area light.
    std::atomic<float> rt_camera_at[3]{};
    /// What a right-click in the scene picks (Mesh marks, Mist sheets): 0 the surface the pixel
    /// shows (through a cut-out's hole, whatever lies behind), 1 the nearest mesh on the ray
    /// with cut-outs solid (a lantern's cage through its holes), 2 sprite textures only (the
    /// picked mesh stays). The picked mesh's box corners on screen (0-1; rt_probe_box_valid 0:
    /// none, or a corner behind the camera), outlined while the menu is open.
    std::atomic<int> rt_pick_target{0}, rt_probe_box_valid{0};
    std::atomic<float> rt_probe_box_u[8]{}, rt_probe_box_v[8]{};
    /// Placed lights (docs/RT_SHADOWS.md, "Placed lights", "Lights per area"); RtAreaLights
    /// keeps them per area in rt_areas.txt. The selected light (its id; -1: none) is the one at
    /// the picked point, or one picked by its marker or in the menu's list; then its values,
    /// whether it is a long distance light and the area it is kept for (0: every area), and the
    /// lights on the picked mesh. The counts: every area's lights, the area's own, area 0's,
    /// the long distance lights lit here (at most RtAreaLights::DistantMax), and the area being
    /// played (AA*100+BB, 0: not known). The menu's request, cleared by RtAreaLights: 1 the
    /// sliders onto light rt_pin_target live, 2 save, 4 add a light at the picked point kept
    /// with the picked mesh, 8 remove light rt_pin_target, 16 add a long distance light at the
    /// picked point, 32 keep light rt_pin_target (one of area 0's) for this area alone.
    std::atomic<int> rt_probe_pin{-1}, rt_probe_pins{0}, rt_pin_count{0};
    std::atomic<int> rt_probe_pin_distant{0}, rt_probe_pin_area{0};
    std::atomic<int> rt_pin_here{0}, rt_pin_everywhere{0}, rt_pin_distant{0}, rt_pin_area{0};
    std::atomic<float> rt_probe_pin_intensity{1.0f}, rt_probe_pin_reach{2.0f},
        rt_probe_pin_r{1.0f}, rt_probe_pin_g{0.56f}, rt_probe_pin_b{0.36f};
    /// The placed-light sliders: intensity, reach (m), colour and the offset from the placed
    /// point (m, world axes), holding the selected light's values while it is edited, else the
    /// next light's. rt_probe_pin_x/y/z: the selected light's stored offset.
    std::atomic<float> rt_light_intensity{1.0f}, rt_light_reach{2.0f};
    std::atomic<float> rt_light_r{1.0f}, rt_light_g{0.56f}, rt_light_b{0.36f};
    std::atomic<float> rt_light_x{0.0f}, rt_light_y{0.0f}, rt_light_z{0.0f};
    std::atomic<float> rt_probe_pin_x{0.0f}, rt_probe_pin_y{0.0f}, rt_probe_pin_z{0.0f};
    /// Area lights (docs/RT_SHADOWS.md, "Area lights"). The sliders' shape (1: an area light, a
    /// lit rectangle; 2: a beam, "Placed beams"), its width and height (m) and the direction
    /// its lit face points (world; the selected light's while it is edited; a new one faces
    /// out of the clicked surface).
    /// Then the same for the selected light, with where it shines (placed point plus offset).
    std::atomic<int> rt_light_panel{0}, rt_probe_pin_panel{0};
    std::atomic<float> rt_light_width{1.0f}, rt_light_height{1.0f};
    std::atomic<float> rt_light_facing[3]{0.0f, 0.0f, 1.0f};
    std::atomic<float> rt_probe_pin_width{1.0f}, rt_probe_pin_height{1.0f};
    std::atomic<float> rt_probe_pin_facing[3]{0.0f, 0.0f, 1.0f};
    std::atomic<float> rt_probe_pin_at[3]{};
    /// An area light's turn about its facing (degrees; 0: its width runs level): the sliders'
    /// and the selected light's.
    std::atomic<float> rt_light_turn{0.0f}, rt_probe_pin_turn{0.0f};
    /// A beam's spread (degrees, its half angle): the sliders' and the selected light's.
    std::atomic<float> rt_light_spread{1.0f}, rt_probe_pin_spread{1.0f};
    /// A beam's aim in degrees down from the panel's facing.
    std::atomic<float> rt_light_beam_tilt{0.0f}, rt_probe_pin_beam_tilt{0.0f};
    /// The placed light whose marker ("Show lamps") the last right-click landed on, or the
    /// one clicked in the menu's list (its menu id; -1: none). RtAreaLights selects it wherever
    /// it shines, since an offset light may float clear of every mesh. The overlay sets it on
    /// every right-click.
    std::atomic<int> rt_pin_pick{-1};
    std::atomic<int> rt_pin_action{0}, rt_pin_target{-1};
    /// Game lamp edits (docs/RT_SHADOWS.md, "Game lamp edits"); RtLampMarks keeps them in
    /// rt_lamp_marks.txt next to the settings and RtBounce applies them. A right-click on a game
    /// lamp's marker ("Show lamps") sets the lamp's life-log id (-1: no such marker was hit,
    /// which deselects) and bumps a click count (RtBounce acts on a change).
    std::atomic<int> rt_lamp_pick{-1}, rt_lamp_pick_serial{0};
    /// The selected lamp, for the menu: whether one is selected, its slot in the lamp table (-1:
    /// not in the table now), its id, whether the game drew it this frame, whether it has an
    /// edit, the game's radius (m) and brightness (its colour's strongest channel), a counter
    /// bumped when the selection or its edit changes outside the menu (the menu then reloads its
    /// sliders), and the edit's values (without an edit, the game's: intensity 1, reach = the
    /// game's radius, white tint). rt_lamp_count: the number of edits.
    std::atomic<int> rt_lamp_sel_valid{0}, rt_lamp_sel_slot{-1}, rt_lamp_sel_id{0},
        rt_lamp_sel_drawn{0}, rt_lamp_sel_edited{0}, rt_lamp_sel_serial{0}, rt_lamp_count{0};
    std::atomic<float> rt_lamp_sel_radius{0.0f}, rt_lamp_sel_brightness{0.0f};
    /// A selected effect light (such as a gunshot's flash), keyed by its shape: every light of
    /// that shape takes the edit. Its hue and the light shader family (0 A, 1 B).
    std::atomic<int> rt_lamp_sel_effect{0}, rt_lamp_sel_family{0};
    std::atomic<float> rt_lamp_sel_hue_r{0.0f}, rt_lamp_sel_hue_g{0.0f}, rt_lamp_sel_hue_b{0.0f};
    /// Whether the selected lamp's edit is one shared by every lamp like it
    /// (RtLampMarks::Alike), and how many lamps in the table are like it, itself included.
    std::atomic<int> rt_lamp_sel_alike{0}, rt_lamp_sel_lamps_alike{0};
    /// A selected carried light (a torch): edited only by its look, with every lamp like it.
    std::atomic<int> rt_lamp_sel_carried{0};
    std::atomic<float> rt_lamp_sel_intensity{1.0f}, rt_lamp_sel_reach{0.0f},
        rt_lamp_sel_r{1.0f}, rt_lamp_sel_g{1.0f}, rt_lamp_sel_b{1.0f};
    /// The menu's sliders and its request (LampAction bits; RtBounce clears it).
    std::atomic<float> rt_lamp_edit_intensity{1.0f}, rt_lamp_edit_reach{0.0f},
        rt_lamp_edit_r{1.0f}, rt_lamp_edit_g{1.0f}, rt_lamp_edit_b{1.0f};
    /// A shared edit's "same brightness at any distance" (RtLampMarks::Edit::steady), in the
    /// selected lamp's edit and in the menu.
    std::atomic<int> rt_lamp_sel_steady{0};
    std::atomic<bool> rt_lamp_edit_steady{false};
    /// Whether the lamp is a fill light (RtLampMarks::Fill: 0 by the rule, 1 yes, 2 no), in the
    /// selected lamp's edit and in the menu. rt_lamp_sel_fill_rule, the rule's verdict on the
    /// selected lamp: 1 a fill light, 0 not, -1 not a light of the map's files.
    std::atomic<int> rt_lamp_sel_fill{0}, rt_lamp_edit_fill{0}, rt_lamp_sel_fill_rule{-1};
    /// A sprite light in the lamp's place shines in the lamp's colour
    /// (RtLampMarks::Edit::keep_colour), in the selected lamp's edit and in the menu.
    /// rt_lamp_sel_replaced: whether a sprite light replaces the selected lamp now.
    std::atomic<int> rt_lamp_sel_keep_colour{0}, rt_lamp_sel_replaced{0};
    std::atomic<bool> rt_lamp_edit_keep_colour{false};
    /// Whether Lamp intensity also scales the sprite light that replaces the selected lamp.
    std::atomic<int> rt_lamp_sel_keep_intensity{0};
    std::atomic<bool> rt_lamp_edit_keep_intensity{false};
    std::atomic<int> rt_lamp_action{0};
    /// Sun marks (docs/RT_SHADOWS.md, "Sun marks"); RtSunMarks keeps them in rt_areas.txt next
    /// to the settings. The area, whether a mark gives its sun, the number of marks. Directions
    /// as azimuth and elevation in degrees: the game's sun, the pointer's, and the sun path
    /// tracing lights from. The menu's request (RtSunMarks clears it): 1 the pointer's direction
    /// live, 2 the edit angles live, 3 remove, 4 the edit angles saved, 5 the edit size live, 6
    /// the edit size saved, 7 undo the live changes, 8 save, 9 the edit brightness live, 10 the
    /// edit brightness saved. Size: the disc's angular diameter in degrees (a mark without one
    /// uses the defaults, rt_areas.txt's area 0). Brightness: times the sun's light (1: the
    /// game's; a mark made by the brightness slider alone keeps the game's direction). The
    /// pointer: where the menu's mouse drags the mark in the scene (0-1). The sun on screen
    /// (0-1, -1: behind the camera): its disc's centre and a point on its rim, for the menu's
    /// circle.
    std::atomic<int> rt_sun_map{0}, rt_sun_marked{0}, rt_sun_count{0}, rt_sun_action{0};
    /// The mark in use is this area's own, not another area's serving here (Remove leaves that).
    std::atomic<bool> rt_sun_mark_here{false};
    /// The area's time of day for the menu (RtGeometryCache::MapTime): the per-area settings
    /// are kept by area and time of day. -1: not known.
    std::atomic<int> rt_area_time{-1};
    std::atomic<float> rt_sun_game_az{0.0f}, rt_sun_game_el{0.0f}, rt_sun_view_az{0.0f},
        rt_sun_view_el{0.0f}, rt_sun_az{0.0f}, rt_sun_el{0.0f}, rt_sun_edit_az{0.0f},
        rt_sun_edit_el{0.0f}, rt_sun_size{0.5f}, rt_sun_edit_size{0.0f},
        rt_sun_brightness{1.0f}, rt_sun_edit_brightness{1.0f};
    std::atomic<float> rt_sun_pick_u{0.5f}, rt_sun_pick_v{0.5f}, rt_sun_disc_u{-1.0f},
        rt_sun_disc_v{-1.0f}, rt_sun_rim_u{-1.0f}, rt_sun_rim_v{-1.0f};
    /// Positioned marks (the disc's place in the world, triangulated from the marking session's
    /// spots): whether the area's mark has one, how far the disc stands (m), and how many spots
    /// the session has read so far.
    std::atomic<int> rt_sun_positioned{0}, rt_sun_readings{0};
    std::atomic<float> rt_sun_distance{0.0f};
    /// Sky marks (docs/RT_SHADOWS.md, "Sky marks"); RtSkyMarks keeps them in rt_areas.txt next
    /// to the settings. The area's sky as path tracing uses it: the area, whether a mark is
    /// saved for it, the number of marks; its colour (brightest channel 1 for the game's;
    /// rt_sky_colour_set 0: the game's, which rt_sky_r/g/b then show), brightness (times Sky
    /// light), and horizon and overhead gains (1: the game's sky). The menu's request (1 the edit
    /// values live, 2 the edit values saved, 3 the colour back to the game's, 4 the area's mark
    /// removed; RtSkyMarks clears it) and its edit values.
    std::atomic<int> rt_sky_map{0}, rt_sky_marked{0}, rt_sky_count{0}, rt_sky_action{0},
        rt_sky_colour_set{0}, rt_sky_edit_colour_set{0};
    std::atomic<float> rt_sky_r{1.0f}, rt_sky_g{1.0f}, rt_sky_b{1.0f}, rt_sky_brightness{1.0f},
        rt_sky_horizon{1.0f}, rt_sky_overhead{1.0f};
    std::atomic<float> rt_sky_edit_r{1.0f}, rt_sky_edit_g{1.0f}, rt_sky_edit_b{1.0f},
        rt_sky_edit_brightness{1.0f}, rt_sky_edit_horizon{1.0f}, rt_sky_edit_overhead{1.0f};
    /// Lamp shadow rays where several lamps reach one point (seen surfaces, bounce light, the
    /// light cache, reflections, the fog): 0 every lamp in reach, 1 one picked lamp, 2 one
    /// picked lamp and none on seen surfaces (for measuring; saved as 1). Live.
    std::atomic<int> rt_lamp_rays{1};
    /// Leaves the game's player light out of path tracing's lights (a fill light at the
    /// player's chest that would cast a large shadow of the player). Live.
    std::atomic<bool> rt_player_light_off{true};
    /// Characters close to a lamp (within 0.3 m: the arm and gun by the hip lantern) shadow it
    /// where they face it; the mesh around the light (a torch head, a lantern's shell) does not.
    /// Off: characters never shadow a lamp that close. Saved, live.
    std::atomic<bool> rt_lamp_core_characters{true};
    /// Lights placed by the map files (RtPlacedLights; mostly fill lights without a lamp) stay
    /// lit when the game stops drawing them in view; it switches some off as the player moves
    /// (docs/RT_SHADOWS.md, "Floating lights"). Off: dropped after 30 undrawn frames on screen,
    /// like any lamp. Saved, live.
    std::atomic<bool> rt_keep_placed_lights{true};
    /// Leaves the map's fill lights out (docs/RT_SHADOWS.md, "Fill lights"): placed lights with
    /// no flame by them (RtPlacedLights::Light::fill), or as a lamp edit says. They take no slot
    /// in the lamp table. Every area. Saved, live.
    std::atomic<bool> rt_fill_lights_off{true};
    /// Lights unmarked sprites that cover what is behind them (smoke, dust, splashes, blood)
    /// as sprites marked lit. Sprites that only add light (flames, sparks, glows) stay as the
    /// game draws them. Saved, live.
    std::atomic<bool> rt_light_sprites{true};
    /// How much of the light's own colour a lit sprite takes: 0, its brightness only, so the
    /// sprite keeps its colour; 1, all of it (brown dust turns grey in blue moonlight). Saved,
    /// live.
    std::atomic<float> rt_lit_sprite_tint{0.1f};
    /// Debug, not saved: every sprite painted flat. Marked mist is white, a lit sprite pink, any
    /// other its texture's own colour.
    std::atomic<bool> rt_particle_debug{false};
    /// Sprite texture marks (RtSpriteMarks; docs/RT_SHADOWS.md, "Sprite marks"), kept in
    /// rt_sprite_marks.txt, not here.
    /// The sprite textures under the menu's probe, front one first: how many (up to
    /// ProbedSpritesMost), and each one's fingerprint, width << 16 | height and SpriteKind.
    std::atomic<int> rt_sprite_probe_count{0};
    std::atomic<unsigned long long> rt_sprite_probe_key[ProbedSpritesMost]{};
    std::atomic<int> rt_sprite_probe_dims[ProbedSpritesMost]{};
    std::atomic<int> rt_sprite_probe_kind[ProbedSpritesMost]{};
    std::atomic<bool> rt_sprite_probe_hidden[ProbedSpritesMost]{};
    std::atomic<bool> rt_sprite_probe_overlay[ProbedSpritesMost]{};
    // Circular particles support texture marks but provide no position stream for place marks.
    std::atomic<bool> rt_sprite_probe_indirect[ProbedSpritesMost]{};
    /// Each listed texture's number of place marks, and the index of the texture drawn
    /// last at the probe (-1: none). Rows keep their order while listed.
    std::atomic<int> rt_sprite_probe_places[ProbedSpritesMost]{};
    std::atomic<int> rt_sprite_probe_front{-1};
    /// Set by the overlay while the cursor is over the menu: the list then drops no row.
    std::atomic<bool> rt_sprite_probe_hold{false};
    /// The menu's request: a SpriteAction on the target texture (the amount actions with
    /// rt_sprite_mark_amount). RtBounce takes it and clears the action.
    std::atomic<int> rt_sprite_mark_action{SpriteActionNone};
    std::atomic<unsigned long long> rt_sprite_mark_target{0};
    std::atomic<float> rt_sprite_mark_amount{3.0f};
    /// The marks for the menu's lists (up to 16 of a kind, SpritePlainMost lit and kept):
    /// fingerprint, width << 16 | height, and a mist mark's fog amount.
    std::atomic<int> rt_sprite_mist_count{0};
    std::atomic<unsigned long long> rt_sprite_mist_key[16]{};
    std::atomic<int> rt_sprite_mist_dims[16]{};
    std::atomic<float> rt_sprite_mist_amount[16]{};
    std::atomic<int> rt_sprite_relit_count{0};
    std::atomic<unsigned long long> rt_sprite_relit_key[16]{};
    std::atomic<int> rt_sprite_relit_dims[16]{};
    std::atomic<int> rt_sprite_hint_count{0};
    std::atomic<unsigned long long> rt_sprite_hint_key[16]{};
    std::atomic<int> rt_sprite_hint_dims[16]{};
    std::atomic<int> rt_sprite_lit_count{0};
    std::atomic<unsigned long long> rt_sprite_lit_key[SpritePlainMost]{};
    std::atomic<int> rt_sprite_lit_dims[SpritePlainMost]{};
    std::atomic<int> rt_sprite_kept_count{0};
    std::atomic<unsigned long long> rt_sprite_kept_key[SpritePlainMost]{};
    std::atomic<int> rt_sprite_kept_dims[SpritePlainMost]{};
    /// The textures whose bursts punch the fog. This is independent of the kinds, so a texture
    /// may also be in one of the lists above.
    std::atomic<int> rt_sprite_burst_count{0};
    std::atomic<unsigned long long> rt_sprite_burst_key[16]{};
    std::atomic<int> rt_sprite_burst_dims[16]{};
    std::atomic<int> rt_sprite_hidden_count{0};
    std::atomic<unsigned long long> rt_sprite_hidden_key[SpritePlainMost]{};
    std::atomic<int> rt_sprite_hidden_dims[SpritePlainMost]{};
    /// The light source marks (RtSpriteMarks::Light) for the menu. RtBounce adds the number of
    /// fires each lights now and how many of those replace a game lamp.
    std::atomic<int> rt_sprite_light_count{0};
    std::atomic<int> rt_sprite_light_id[SpriteLightsMost]{};
    std::atomic<unsigned long long> rt_sprite_light_key[SpriteLightsMost]{};
    std::atomic<int> rt_sprite_light_dims[SpriteLightsMost]{};
    std::atomic<int> rt_sprite_light_place[SpriteLightsMost]{};
    std::atomic<int> rt_sprite_light_area[SpriteLightsMost]{};
    std::atomic<float> rt_sprite_light_at[SpriteLightsMost][3]{};
    std::atomic<float> rt_sprite_light_intensity[SpriteLightsMost]{};
    std::atomic<float> rt_sprite_light_reach[SpriteLightsMost]{};
    /// The mark's reference fire size, and the smallest and largest fire it lights now
    /// (metres; 0: none).
    std::atomic<float> rt_sprite_light_size[SpriteLightsMost]{};
    std::atomic<float> rt_sprite_light_smallest[SpriteLightsMost]{};
    std::atomic<float> rt_sprite_light_largest[SpriteLightsMost]{};
    std::atomic<float> rt_sprite_light_colour[SpriteLightsMost][3]{};
    std::atomic<int> rt_sprite_light_lit[SpriteLightsMost]{};
    std::atomic<int> rt_sprite_light_replacing[SpriteLightsMost]{};
    /// Whether the texture's sprites use a vertex layout that cannot be read.
    std::atomic<int> rt_sprite_light_unread[SpriteLightsMost]{};
    /// The menu's edit of a mark: intensity, reach, r, g, b, reference fire size.
    std::atomic<float> rt_sprite_light_edit[6]{};
    // Sprite light settings for all marks (docs/RT_SHADOWS.md, "Sprite lights"). Saved, live.
    std::atomic<bool> rt_fire_flicker{true};
    /// Result of the menu's last light source request, and a serial that increments with
    /// each: 0 none, 1 marked, 2 no sprite found under the probe, 3 area unknown, 4 list
    /// full, 5 place mark removed, 6 no place mark there.
    std::atomic<int> rt_sprite_light_note{0}, rt_sprite_light_note_serial{0};
    /// The textures whose sprites recently came and went as a burst near the camera
    /// (RtSpriteBursts::Lately), widest first: how many, and each one's fingerprint, width
    /// << 16 | height, and its latest burst's peak sprite count, radius (m), length (s),
    /// distance from the camera (m) and how long ago it ended (s).
    std::atomic<int> rt_sprite_lately_count{0};
    std::atomic<unsigned long long> rt_sprite_lately_key[SpriteBurstsListed]{};
    std::atomic<int> rt_sprite_lately_dims[SpriteBurstsListed]{};
    std::atomic<int> rt_sprite_lately_sprites[SpriteBurstsListed]{};
    std::atomic<float> rt_sprite_lately_radius[SpriteBurstsListed]{};
    std::atomic<float> rt_sprite_lately_lasted[SpriteBurstsListed]{};
    std::atomic<float> rt_sprite_lately_away[SpriteBurstsListed]{};
    std::atomic<float> rt_sprite_lately_ago[SpriteBurstsListed]{};
    /// Volumetric fog (docs/RT_SHADOWS.md, "Volumetric fog"): a ground-hugging medium lit by the
    /// path-traced light around it, the moon and the lamps (with their shadows), composited
    /// after the game's own fog. Its density (1/m at the ground), the height over the ground in
    /// which it thins by e (m), the wind drifting its noise (m/s), the glow toward a light
    /// (Henyey-Greenstein g), the three lights' strengths, its colour, the froxel grid's reach
    /// (m). Saved, live.
    /// `rt_fog_view` (debug, not saved): 0 shaded, 1 the fog alone, 2 its density, 3 the
    /// transmittance, 4 the far haze alone, 5 the air's flow.
    std::atomic<bool> rt_fog{true};
    /// Replaces Mist and Mist hint sprites with fog. When off, path tracing lights the sprites.
    std::atomic<bool> rt_reactive_mist{true};
    /// Simulates local airflow so moving bodies and impacts can push and clear the fog.
    std::atomic<bool> rt_fog_physics{true};
    // Global fog controls, independent of quality presets and area looks.
    std::atomic<int> rt_fog_physics_area{FogPhysicsMax}; // Horizontal airflow extent in metres.
    std::atomic<bool> rt_fog_slow_offscreen{false}; // Refresh every 16 frames instead of 4.
    std::atomic<bool> rt_fog_pair_near_layers{false};
    std::atomic<bool> rt_fog_parallel_filter{false};
    /// Settled fog samples every other frame to reduce lighting work. Saved, live.
    std::atomic<bool> rt_fog_rest{true};
    std::atomic<float> rt_fog_density{0.015f}, rt_fog_height{3.0f}, rt_fog_wind{0.5f},
        rt_fog_forward{0.4f}, rt_fog_ambient{1.0f}, rt_fog_sun{1.0f}, rt_fog_lamps{1.0f},
        rt_fog_distance{64.0f}, rt_fog_r{1.0f}, rt_fog_g{1.0f}, rt_fog_b{1.0f};
    std::atomic<int> rt_fog_view{0};
    /// Relit smoke (sprites of a texture marked relit) leaves fog of its own where it
    /// floats: times its sprites' opacity per metre (0-4; 0: none, 1: about as thick as the
    /// smoke itself). Separate from the marked mist's fog and its controls. Saved, live.
    std::atomic<float> rt_fog_smoke_amount{0.0f};
    /// Scales the beam a tinted window casts into the fog, on top of the window's light slider:
    /// the shaft's brightness against the panel glow lighting the room (0.25-32). Saved, live.
    std::atomic<float> rt_fog_window_beam{8.0f};
    /// The fog's density where the marked mist sprites float (1/m; the Everywhere density is
    /// rt_fog_density). Saved, live.
    std::atomic<float> rt_fog_puff_density{0.4f};
    std::atomic<float> rt_fog_shape_fill{1.0f}, rt_fog_mist_height{0.0f};
    std::atomic<float> rt_fog_game{1.0f};
    /// Keep the game's fog in every area while preserving the saved fog look. Saved, live.
    std::atomic<bool> rt_keep_game_fog{false};
    /// The far haze (docs/RT_SHADOWS.md, "Far haze"): a second fog layer for the distance,
    /// worked out per pixel by a formula instead of in the froxel grid, so the near fog's
    /// density need not serve the far scenery too. It begins `start` m from the camera, has
    /// `density` (1/m; 0: no haze) at its floor and below, thins by e every `height` m above
    /// (0: no limit), and replaces at most `max` of the picture, `over_sky` of that where the
    /// sky shows. The floor is the world height `floor` (m) with `floor_on`, so the haze stays
    /// in the low ground; without, it is the camera's height. Lit by the sky toward the
    /// horizon, the sun or moon (unshadowed) and the area's long distance lights, each scaled
    /// by its strength, in its own colour. Saved, live, per area.
    std::atomic<float> rt_fog_far_density{0.0f}, rt_fog_far_start{60.0f},
        rt_fog_far_height{25.0f}, rt_fog_far_max{0.8f}, rt_fog_far_sky{1.0f},
        rt_fog_far_sun{1.0f}, rt_fog_far_lights{1.0f}, rt_fog_far_r{1.0f}, rt_fog_far_g{1.0f},
        rt_fog_far_b{1.0f}, rt_fog_far_floor{0.0f}, rt_fog_far_over_sky{1.0f};
    std::atomic<bool> rt_fog_far_floor_on{false};
    /// The fog drifts with the game's wind (docs/RT_SHADOWS.md, "Fog follows the game's
    /// wind"): times the horizontal velocity of the game's mist and smoke sprites while any are
    /// in view; Fog wind's steady drift takes over as they leave it. 0: Fog wind only. Saved,
    /// live, per area.
    std::atomic<float> rt_fog_wind_follow{1.0f};
    /// The Everywhere fog gathered into smoke-like wisps (docs/RT_SHADOWS.md, "Fog wisps"):
    /// 0 the even fog with its soft 6 m noise, 1 about half the air clear and the same fog in
    /// all drawn into curling wisps down to half a metre across. Saved, live, per area.
    std::atomic<float> rt_fog_detail{0.0f};
    /// The wisps' style (both kinds; docs/RT_SHADOWS.md, "Fog wisps", "Curled wisps"): 0 soft
    /// (bent by a plain noise), 1 swirled (bent along a swirling flow, curl noise), 2 curled
    /// (gradient noise bent by two curl flows, turning in place, moving with one wind that walls
    /// and bodies stop). Saved, live, per area.
    std::atomic<int> rt_fog_wisp_style{0};
    /// The same wisps inside the marked sprites' fog and the mist hints' mist. 0 the mist as it lies,
    /// 1 all of it drawn into wisps in rt_fog_wisp_style, their widest bodies
    /// rt_fog_mist_detail_size m across. Saved, live, per area.
    std::atomic<float> rt_fog_mist_detail{0.0f}, rt_fog_mist_detail_size{5.0f};
    /// The ground mist (docs/RT_SHADOWS.md, "Ground mist"): fog of rt_fog_level_density per
    /// metre (0: none) lying on the ground as a heavy fluid. The sprites marked mist hint
    /// (their centres + rt_fog_level_offset m) feed it to the ground under them, toward
    /// rt_fog_level_height m deep; it flows downhill, gathers in low places and thins out
    /// about rt_fog_level_reach m from where it is fed (rt_bounce.comp MistMain). It stands
    /// no higher than rt_fog_level_height anywhere. Independent of the marked mist's and
    /// the fog source's settings. Saved, live, per area.
    std::atomic<float> rt_fog_level_density{0.0f}, rt_fog_level_reach{16.0f};
    std::atomic<float> rt_fog_level_height{1.0f}, rt_fog_level_offset{0.0f};
    /// Scales how hard the game's wind pushes the ground mist (rt_bounce.comp MistMain: it banks
    /// up against walls on the wind side; 0: the wind leaves it be). Saved, live, per area.
    std::atomic<float> rt_fog_level_wind{1.0f};
    /// How much denser the ground mist may get where it gathers (low places). It stands no
    /// higher than rt_fog_level_height, so what gathers above that makes it denser, up to this
    /// many times, and the rest is lost (rt_bounce.comp MistDensest). 1: no denser. Saved,
    /// live, per area.
    std::atomic<float> rt_fog_level_dense{2.0f};
    /// The share of the fog's scattering that glows toward lights (rt_fog_forward); the rest
    /// scatters the same way in every direction, so a beam seen from the side still shows.
    /// 1: all of it, as a single glow. Saved, live, per area.
    std::atomic<float> rt_fog_forward_share{0.5f};
    /// Fine dust in the air that only the window lights' beams light (1/m): it adds to the
    /// fog's density for them alone, so thin air shows a shaft while the room's haze and thick
    /// mist stay as they are. It thins out where the fog does. 0: none. Saved, live, per area.
    std::atomic<float> rt_fog_beam_dust{0.0f};
    /// The wisps (both kinds) shaped into round billows with creases between: Worley noise in
    /// place of all but their widest octave. Saved, live, per area.
    std::atomic<bool> rt_fog_worley{false};
    /// The wisps (both kinds) drawn out into thin strands: 0 bodies of smoke, 1 the same fog
    /// along thin curving sheets with four fifths of the air clear. Saved, live, per area.
    std::atomic<float> rt_fog_stringy{0.0f};
    /// The game's wind as measured now, for the menu (RtBounce publishes it): m/s along the
    /// world's x and z, how far it is trusted (0-1) and the sprites followed this frame.
    std::atomic<float> rt_game_wind_x{0.0f}, rt_game_wind_z{0.0f}, rt_game_wind_trust{0.0f};
    std::atomic<int> rt_game_wind_sprites{0};
    /// The game's own distance fog where the player stands, for the menu's "Start from the
    /// game's fog" (RtBounce::NoteFogTable; not saved): the share of the picture it replaces at
    /// most, the distance it begins at (m), its density (1/m, as e^-x). An amount of 0: none
    /// read yet, or the area has none.
    std::atomic<float> rt_fog_game_amount{0.0f}, rt_fog_game_start{0.0f},
        rt_fog_game_density{0.0f};
    /// The game's own height fog there, for "Floor from the game's height fog" (not saved):
    /// its amount (0: none read yet, or none that thickens downward), how far under the camera
    /// it is whole (m) and the height over which it builds up to that (m).
    std::atomic<float> rt_fog_game_floor_amount{0.0f}, rt_fog_game_floor_under{0.0f},
        rt_fog_game_floor_span{0.0f};
    /// The fog per area (RtAreaFog; docs/RT_SHADOWS.md, "Per-area settings"), kept in
    /// rt_areas.txt, not here. By FogLook::Key: the look in use (the area's own values over the
    /// defaults) and the defaults (rt_areas.txt's area 0 over the ini's values above). Then the
    /// area (0: not known yet; the defaults are in use and edited), the keys it sets for this
    /// time of day (FogLook::Bit), the others it sets for every time of day, and how many areas
    /// and times of day have fog of their own. The menu's request (RtAreaFog clears it and the
    /// masks): 1 the edit values of the keys in rt_fog_edit_mask onto the area's time of day
    /// live, 2 the same saved, 3 remove this time of day's own fog, 4 make the look in use the
    /// defaults (every key into area 0, the area's values kept), 5 the keys in
    /// rt_fog_reset_mask no longer this time of day's own, 6 those keys removed from the area's
    /// values for every time of day. Then the menu's edit values.
    std::atomic<float> rt_fog_area[FogLook::Count]{}, rt_fog_default[FogLook::Count]{};
    std::atomic<int> rt_fog_area_map{0}, rt_fog_area_count{0};
    std::atomic<FogLook::Mask> rt_fog_area_own{0}, rt_fog_area_shared{0};
    std::atomic<float> rt_fog_edit[FogLook::Count]{};
    std::atomic<int> rt_fog_action{0};
    std::atomic<FogLook::Mask> rt_fog_edit_mask{0}, rt_fog_reset_mask{0};
    /// Debug, not saved: path tracing leaves out every lamp, so only the moon and the sky
    /// light the scene. Live.
    std::atomic<bool> rt_lamps_hidden{false};
    /// Debug, not saved: every lamp path tracing knows is marked on screen with its state
    /// (BbLampMarkers; docs/RT_SHADOWS.md, "Floating lights"). Live.
    std::atomic<bool> rt_lamp_markers{false};
    /// Not saved: the picked mesh is tinted and outlined in the scene while the menu is open
    /// (BbMeshHighlight). Off for a clean look at the picture or a screenshot.
    std::atomic<bool> rt_pick_tint{false};
    /// Debug: the menu asks for the game's light list in the log, once.
    std::atomic<bool> rt_lamp_list_log{false};
    /// Bounces per path (1-4): each path continues from its hit, picking up the light there, so
    /// light reaches further (into rooms from doors and windows).
    std::atomic<int> rt_bounce_count{2};
    /// Eye adaptation adjusts the path-traced scene before the game's bloom and tone mapping.
    /// Meter the finished scene for automatic exposure.
    std::atomic<bool> rt_gi_eye{true};
    std::atomic<float> rt_eye_bias{0.0f};
    std::atomic<float> rt_eye_recovery{0.5f};
    std::atomic<float> rt_eye_knee{0.5f};
    /// Let Automatic lift dark areas separately by distance.
    std::atomic<bool> rt_eye_local{true};
    std::atomic<float> rt_eye_local_strength{1.0f};
    /// Debug, not saved. Show the extra gain from local exposure.
    std::atomic<bool> rt_debug_local_exposure_map{false};
    std::atomic<float> rt_gi_eye_max{6.0f};
    std::atomic<float> rt_gi_eye_min{0.6f};
    std::atomic<bool> rt_glare{true};
    /// Full RT GI: also switch off the sun pass's camera-relative light on the player (light 2
    /// of its class, brighter than the moon), whose lit side follows the camera.
    std::atomic<bool> rt_gi_camera_light_off{true};
    /// RT reflections (docs/RT_SHADOWS.md, "RT reflections"), on the bounce's passes: glossy
    /// surfaces reflect what the rays hit, weighted by the game's Fresnel and added to the
    /// specular light.
    std::atomic<bool> rt_reflect{true};
    std::atomic<float> rt_reflect_strength{1.0f};
    /// Rays per cell on the glossiest surfaces (1-ReflectRaysMax); the rougher tiers derive from
    /// it (ReflectRaysByTier). Saved, live.
    std::atomic<int> rt_reflect_rays{4};
    /// Reflections path traced (docs/RT_SHADOWS.md, "Reflections path traced"): how many
    /// surfaces a reflection ray may follow (a mirror reflects it on, a see-through pane lets
    /// it through; 1: it ends at its first hit). Saved, live.
    std::atomic<int> rt_reflect_bounces{3};
    std::atomic<bool> rt_glass_refraction_on{true};
    std::atomic<bool> rt_metal_reflections{true};
    /// Sharp highlights (docs/RT_SHADOWS.md, "Sharp highlights") for metals only, chosen per
    /// pixel by F0 so that other materials do not turn slick. The amount (0-1) lifts metals'
    /// gloss toward 1 (tighter highlight and reflection lobes; rt_material.glsl ShadedGloss)
    /// and, under the game's own formulas, their grazing Fresnel toward gloss; cloth, skin,
    /// stone, wood and the ground keep the game's values. Off: the image as the game's
    /// materials say. Saved, live.
    std::atomic<bool> rt_sharp_metal{false};
    /// Debug, not saved: the picture shows the reflections alone.
    std::atomic<bool> rt_reflect_only{false};
    // Stabilize rough reflection samples. Saved and independent of quality presets.
    std::atomic<bool> rt_stable_reflections{false};
    // Favor sharper reflections within the existing bounce sample budget.
    std::atomic<bool> rt_prioritize_sharp_reflections{false};
#ifndef BB_PT_PUBLIC
    // Compare path termination and reflection reuse independently.
    std::atomic<bool> rt_debug_bounce_roulette{false};
    std::atomic<bool> rt_debug_share_cell_ray{false};
    // Compare sampling one side for direct light on uncovered leaves.
    std::atomic<bool> rt_debug_leaf_direct{false};
    // Evaluate matched static material programs directly in the main trace for this session.
    std::atomic<bool> rt_debug_direct_materials{false};
    // Compare direct material evaluation independently in the two reflection passes.
    std::atomic<bool> rt_debug_direct_reflect{false};
    std::atomic<bool> rt_debug_direct_sharp{false};
    // Compare a coarse color estimate for eligible rough reflection hits.
    std::atomic<bool> rt_debug_rough_estimate{false};
    // Compare skipping fog probe calculations when no probe is active for this session.
    std::atomic<bool> rt_debug_lean_fog{false};
    // Compare half-rate main trace backends for this session and show the active backend.
    // 0 uses compute, 1 uses ray generation and 2 uses ray generation with SER.
    std::atomic<int> rt_debug_main_pipeline{1};
    std::atomic<int> rt_active_main_pipeline{0};
    // Compare reflection dispatch backends for this session and show the one in use.
    // 0 uses compute, 1 uses ray generation and 2 uses ray generation with SER.
    std::atomic<int> rt_debug_reflection_pipeline{0};
    std::atomic<int> rt_active_reflection_pipeline{0};
    // Compare reserving precise ray origins for edges and uncertain surfaces.
    std::atomic<bool> rt_debug_selective_origins{false};
    // Compare the diffuse bounce's floor search during the current session.
    std::atomic<bool> rt_debug_reject_self_floor{false};
    // Use the previous frame for diffuse bounces unless disabled at startup.
    std::atomic<bool> rt_debug_diffuse_picture{[] {
        const char* value = std::getenv("BB_PT_DIFFUSE_PICTURE");
        return !(value && value[0] == '0' && value[1] == '\0');
    }()};
    // Keep nearby ray-hit textures unless their arena is nearly full.
    std::atomic<bool> rt_debug_keep_near_uv{[] {
        const char* value = std::getenv("BB_PT_KEEP_NEAR_UV");
        return value && value[0] == '1' && value[1] == '\0';
    }()};
    // Give a new cutout another draw when this frame's shared attribute space is full.
    std::atomic<bool> rt_debug_retry_alpha{[] {
        const char* value = std::getenv("BB_PT_RETRY_ALPHA");
        return value && value[0] == '1' && value[1] == '\0';
    }()};
    // Compare grouping settled foliage during this session to reduce the number of ray tracing meshes.
    std::atomic<bool> rt_debug_merge_foliage{[] {
        const char* value = std::getenv("BB_PT_MERGE_FOLIAGE");
        return value && value[0] == '1' && value[1] == '\0';
    }()};
    // Compare checking solid moon shadow blockers before evaluating light through leaves.
    std::atomic<bool> rt_debug_solid_moon{false};
    // Compare checking scenery and character blockers with one query near lamps.
    std::atomic<bool> rt_debug_combined_lamp_core{false};
    // Compare nearby lamp lists for this session: 0 off, 1 cache only, 2 cache and secondary hits.
    std::atomic<int> rt_debug_lamp_grid{0};
    // Use about eight candidates only when updating the built-in radiance cache.
    static constexpr int CacheOnlyLampCandidates = -8;
    // Positive targets also apply to diffuse bounces. Zero keeps all candidates.
    std::atomic<int> rt_debug_indirect_lamp_candidates{0};
    // Compare early rejection of transparent regions on cached leaf cards for this session.
    std::atomic<bool> rt_debug_cutout_mask{false};
#ifdef BB_SHARC
    // Keep session requests separate from which SHaRC mode the last frame used.
    std::atomic<bool> rt_debug_sharc{false};
    std::atomic<bool> rt_debug_sharc_shared{false};
    std::atomic<bool> rt_debug_sharc_early{false};
    std::atomic<bool> rt_active_sharc{false};
    std::atomic<bool> rt_active_sharc_shared{false};
    // Report renderer standby reasons as string literals with static lifetime.
    std::atomic<const char*> rt_sharc_problem{nullptr};
#endif
    // Compare directional and uniform sky lighting during the current session.
    std::atomic<bool> rt_debug_directional_sky{[] {
        const char* value = std::getenv("BB_PT_DIRECTIONAL_SKY");
        return !(value && value[0] == '0' && value[1] == '\0');
    }()};
#endif
    /// Marked glass (window and door panes, lamp cases) lets the sun's and lamps' shadow rays
    /// and AO through. Off: it blocks them like any surface.
    std::atomic<bool> rt_glass_through{true};
    /// See-through glass: the game's own draws of the marked glass are left out (what is
    /// behind it shows, drawn and lit by the game) and the glass's RT reflection goes over it.
    std::atomic<bool> rt_glass_see_through{true};
    /// See-through glass: scales its RT reflection and the lamps' highlights on it (0-4).
    std::atomic<float> rt_glass_reflect{1.0f};
    std::atomic<float> rt_glass_grime{0.3f};
    /// Glass and mirrors reflect with one exact ray per pixel (full resolution, no history);
    /// off: the half-resolution reflections of other surfaces.
    std::atomic<bool> rt_reflect_sharp{true};
    /// Debug, not saved: tint the ray-traced scene's glass cyan.
    std::atomic<bool> rt_glass_show{false};
    /// Debug, not saved: the left half of the picture shows the textures' albedo, the right
    /// half the game's.
    std::atomic<bool> rt_albedo_debug{false};
    /// Set by the renderer: why path tracing cannot run (null: it can, or RT is off).
    std::atomic<const char*> rt_bounce_problem{nullptr};
    /// Path tracing (docs/RT_SHADOWS.md, "Path tracing"): one integrator per pixel replaces the
    /// game's whole diffuse light (sun pass, lamps, ambient): the lamps and the moon with soft
    /// RT shadows (leaves cut out), the G-buffer's normals, a path through the scene for the
    /// sky and the bounced light; a temporal + edge-aware spatial denoiser. Implies full RT GI
    /// (baked light hidden, fake fill and camera lights off, eye adaptation). Uses the GI's
    /// Bounces, Sky light, Bounce surface brightness, radiance cache and picture settings.
    /// rt_path_view (debug, not saved): 0 all, 1 direct light only, 2 indirect light only,
    /// 3 the direct light's history length (red: new, green: settled), 4 specular only,
    /// 5 the path trace's cost (TRACE PATH's PATH_COST variant).
    /// Saved, live.
    std::atomic<PtQuality> rt_quality{PtQuality::High};
    std::atomic<bool> rt_extra_indirect{true};
    std::atomic<bool> rt_extra_rough{false};
    std::atomic<int> rt_fog_quality{FogQualityCount - 1};
    std::atomic<bool> rt_path{false};
    // Match the first diffuse ray origin to the visible surface to reduce light leaks. Saved, live.
    std::atomic<bool> rt_precise_ray_origins{false};
    // Match ordinary reflection ray origins to visible surfaces. Saved independently of diffuse.
    std::atomic<bool> rt_precise_reflection_origins{false};
    std::atomic<int> rt_path_view{0};
    /// rt_close_bounces (docs/RT_SHADOWS.md, "Close bounces"): a path's hit closer than one
    /// radiance-cache patch takes its own direct light (shadow rays) and only the cache's
    /// bounced share, instead of the cache's or the picture's light there: under a hat brim
    /// or in a corner the patch also holds the lit side. Saved, live.
    std::atomic<bool> rt_close_bounces{true};
    /// rt_half_bounce (docs/RT_SHADOWS.md, "Bounced light at half rate"): the path's bounce is
    /// traced on half the pixels (a checkerboard alternating each frame) at twice the weight.
    /// Saved, live.
    std::atomic<bool> rt_half_bounce{true};
    /// rt_water (docs/RT_SHADOWS.md, "Water"): meshes marked Water reflect and refract as
    /// water (IOR 1.33 Fresnel, GGX-sampled reflection, refraction to what lies below with
    /// absorption over RtTuning::WaterClarity); glossy upward-facing ground (wet spots) takes a
    /// per-pixel GGX-sampled reflection ray. The game's forward water (the sewer) is shaded the
    /// same way (docs/RT_SHADOWS.md, "The water surface path traced"); its shader is replaced
    /// at the start, so switched on later it takes full effect at the next start
    /// (RtBounce::WaterSurface()). Needs RT reflections. Saved, live.
    std::atomic<bool> rt_water{true};
    /// Diagnostics for the path-traced water surface (menu "Water surface view"; env
    /// BB_RT_WATER_DEBUG, not saved): 0 shaded, 1 the reflection alone, 2 the bottom alone
    /// (magenta: no bottom hit), 3 the normal, 4 Fresnel (red) and transmission (green).
    std::atomic<int> rt_water_debug{0};
#ifndef BB_PT_PUBLIC
    // Keep each water pixel's color intact for a live comparison with the packed color.
    std::atomic<bool> rt_water_full_color{false};
    // Allow a session-only comparison with the tint at full strength.
    std::atomic<bool> rt_water_original_tint_fade{true};
    std::atomic<bool> rt_debug_smooth_fog_surfaces{true};
    std::atomic<bool> rt_debug_smooth_fog_rows{true};
#endif
    /// The menu's "Restart lighting": clears the light caches once (read and reset by the
    /// renderer; not saved). The same happens by itself after a loading screen.
    std::atomic<bool> rt_path_restart{false};
    /// Saved preference: Built-in (0), DLSS Ray Reconstruction (1) or optional NRD-SH (2).
    std::atomic<int> rt_path_denoiser{1};
    /// Keep the renderer's result and any fallback reason separate from the saved preference.
    std::atomic<ActiveDenoiser> rt_active_denoiser{ActiveDenoiser::Inactive};
    std::atomic<const char*> rt_rr_problem{nullptr};
    std::atomic<const char*> rt_nrd_problem{nullptr};
    // Keep the requested sampler separate from the sampler used on the last frame.
    std::atomic<LightSampling> rt_light_sampling{DefaultLightSampling};
    std::atomic<LightSampling> rt_active_light_sampling{LightSampling::Standard};
#ifndef BB_PT_PUBLIC
    // Start at the original skylight strength for each session's comparison.
    std::atomic<float> rt_restir_sky_gain{1.0f};
    // Keep indirect lighting comparisons session-only so each load starts at the baseline.
    std::atomic<float> rt_debug_indirect_strength{1.0f};
    std::atomic<float> rt_debug_bounce_brightness{1.0f};
    std::atomic<float> rt_debug_bounce_colour{0.0f};
    std::atomic<float> rt_debug_sky_bounce{1.0f};
    std::atomic<float> rt_debug_sun_bounce{1.0f};
    std::atomic<float> rt_debug_lamp_bounce{1.0f};

    void ResetIndirectLighting() {
        rt_debug_indirect_strength = 1.0f;
        rt_debug_bounce_brightness = 1.0f;
        rt_debug_bounce_colour = 0.0f;
        rt_debug_sky_bounce = 1.0f;
        rt_debug_sun_bounce = 1.0f;
        rt_debug_lamp_bounce = 1.0f;
    }
#endif
#ifdef BB_NRD
    // Session-only comparison. Changing the prepass radius resets NRD history.
    std::atomic<bool> rt_debug_nrd_narrow{false};
    // Resolve the same denoised diffuse signal with directional detail for this session.
    std::atomic<bool> rt_debug_nrd_detail{false};
    // Keep the session request separate from the last successful reflection dispatch.
    std::atomic<bool> rt_debug_nrd_reflections{false};
    std::atomic<bool> rt_nrd_reflections_active{false};
#endif
    /// Hide baked diffuse (G-buffer 4) or specular (G-buffer 5 RGB) before the ambient pass.
    /// BB_RT_MEASURE enables periodic statistics for both buffers at startup.
    std::atomic<bool> rt_hide_baked_diffuse{false};
    std::atomic<bool> rt_hide_baked_specular{false};
    std::atomic<bool> rt_measure_baked{false};
    std::atomic<bool> rt_supported{false};
    std::atomic<const char*> rt_problem{nullptr};
    /// Frame generation and the frames per game frame (2x with FSR 3.1, up to 4x with DLSS on
    /// RTX 50). dlssg_max_multiplier: 1 without DLSS Frame Generation.
    std::atomic<int> frame_gen{FrameGenOff};
    /// Session fallback is separate from the saved ML-FG selection.
    std::atomic<int> fg401_fallback{-1};
    std::atomic<int> fg401_fallback_source{-1};
    int ActiveFrameGen() const {
        const int selected = frame_gen.load();
        const int fallback = fg401_fallback.load();
        return IsMlFrameGen(selected) && fg401_fallback_source.load() == selected && fallback >= 0
                   ? fallback : selected;
    }
    std::atomic<int> frame_gen_multiplier{2};
    /// At most the frames the display shows between two of the game's (an uncapped game then
    /// gets fewer generated frames); off: the multiplier as chosen.
    std::atomic<bool> frame_gen_fit_display{false};
    std::atomic<bool> fg401_supported{false};
    std::atomic<const char*> fg401_problem{nullptr};
    std::atomic<bool> fg402_supported{false};
    std::atomic<const char*> fg402_problem{nullptr};
    bool MlFgSupported(int provider) const {
        return provider == FrameGenFsr402 ? fg402_supported.load() : fg401_supported.load();
    }
    const char* MlFgProblem(int provider) const {
        return provider == FrameGenFsr402 ? fg402_problem.load() : fg401_problem.load();
    }
    std::atomic<bool> frame_gen_hdr{false};
    std::atomic<int> dlssg_max_multiplier{1};
    std::atomic<const char*> frame_gen_problem{nullptr};
    /// Generated frames per game frame the display has room for now (0: paused), and its
    /// refresh rate (the presenter's measure, for the menu).
    std::atomic<int> frame_gen_now{0};
    std::atomic<int> frame_gen_display_hz{0};
    /// The game's own frame rate (presenter, game frames only), shown beside the total when
    /// frame generation adds frames.
    std::atomic<float> game_fps{0.0f};
    /// The time from the game starting a frame to the GPU finishing it, smoothed
    /// (vk_low_latency.cpp), and the low latency mode: 0 off, 1 Reflex, 2 Reflex + Boost,
    /// 3 Anti-Lag 2, 4 pacing only.
    std::atomic<float> latency_ms{0.0f};
    std::atomic<int> latency_mode{0};
    /// The game's frame rate cap frame generation needs (VideoOut applies it), 0 for none: with
    /// FIFO presentation (V-Sync; AMD has no Mailbox) at most refresh / (generated + 1), or each
    /// extra frame waits for the display and generation pauses.
    std::atomic<int> frame_gen_flip_limit{0};
    /// Why this GPU runs without object motion vectors whatever the setting says (vk_object_motion.cpp:
    /// RX 6000 and older, under 6 GB of VRAM), nullptr when the setting decides.
    std::atomic<const char*> object_motion_unavailable{nullptr};

    /// Startup settings for the explicit BB_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    int startup_fsr411_backend = Fsr411Vulkan;
    bool startup_object_motion_cache = false;
    bool startup_effects[EffectCount]{};
    int startup_model_lod = 0;
    bool startup_rt_shadows = false; ///< decides the forced LOD patch (patches.py)
    bool startup_rr_priority = false; ///< startup overrides for the live DLSS scene
    int startup_output_res = OutputDefault;
    int startup_hud_position = 100;
    int startup_fov = FovDefault;
    int startup_fps_mode = FpsUncap;
    int startup_frame_cap = FrameCapAuto;
    int startup_live_resolution = 0;
};

Values& Get();
// An actual path-traced scene is required. Leave renderer visualizations unmodified.
inline bool PostScene(const Values& v, bool traced) {
    return traced && v.rt_path && v.rt_shadows && v.debug_view == DebugNone &&
           v.rt_path_view == 0 && v.rt_fog_view == 0 && v.rt_water_debug == 0 &&
           !v.rt_reflect_only && !v.rt_albedo_debug && !v.rt_glass_show && !v.rt_particle_debug &&
           !(v.rt_gi_eye && v.rt_eye_local && v.rt_debug_local_exposure_map);
}

inline float PostSharpness(const Values& v, bool traced) {
    const int strength = v.post.sharpness.load();
    if (strength <= 0 || v.sharpen || v.upscaler == UpscalerOff || !PostScene(v, traced)) {
        return 0.0f;
    }
    return float(std::min(strength, 100)) / 100.0f;
}

inline PostGrade SceneGrade(const Values& v, bool traced) {
    const int style = v.post.style.load();
    if (style > 0 && style < int(v.post.strength.size()) && !v.post.compare && PostScene(v, traced)) {
        const int tone = v.post.tone.load();
        auto result = MakePostGrade(style, v.post.strength[style], tone);
        if (result.Active()) {
            if (v.post.split) result.flags |= PostGrade::Split;
#ifndef BB_PT_PUBLIC
            // An explicit tone override must still take precedence over the preset curve.
            if (style == 1 && tone == 0 && v.post.strong_realism) {
                result.flags |= PostGrade::StrongRealism;
            }
#endif
        }
        return result;
    }
    return {};
}

/// The next start needs the live HDR scene for Ray Reconstruction (scripts/patches.py).
bool RrPriority();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Applies a named quality preset or restores the saved Custom values.
void SelectPtQuality(PtQuality quality);
// Standard and Probabilistic update the saved choice. Experimental modes apply for this session.
void SelectLightSampling(LightSampling mode);
LightSampling RegularLightSampling();
void RestoreRegularLightSampling();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411, const char* fsr411_problem = nullptr);
/// Linux: whether the FSR 4.1.2 replay can run (device and set); a loaded fsr412 choice that
/// cannot uses FSR 3.1 before the first frame, as ConfigureUpscalerSupport does.
void ConfigureFsr412Replay(bool supported, const char* problem);
/// Explicit selection/retry; unlike runtime fallback this may change the saved choice.
void SelectUpscaler(int provider);
void UpscalerFailure(int provider);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// After device creation: ray query availability; rt_shadows stays off without it.
void ConfigureRtSupport(bool available, const char* problem);
void ConfigureFg401Support(bool available, const char* problem, int provider = FrameGenFsr401);
void SelectFrameGen(int provider);
void FrameGenFailure(int provider, const char* problem);
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// The cache keeps its startup behavior; provider changes apply live.
bool FsrSettingsNeedRestart();
/// Writes the file (menu changes).
void Save();

/// The volumetric fog's look as the ini has it (the defaults every area starts from), one
/// value per FogLook::Key, and the same written back (the caller saves).
FogLook::Values DefaultFogLook();
/// Applies the global game fog preference to a frame's resolved fog look.
void ApplyGameFogOverride(FogLook::Values& look, bool keep);
void SetDefaultFogLook(const FogLook::Values& values);
float FogLookValue(const Values& v, FogLook::Key key);
void SetFogLookValue(Values& v, FogLook::Key key, float value);

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);
const char* FrameGenName(int frame_gen);

} // namespace BbSettings
