// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: RtBounce, the host side of rt_bounce.comp (docs/RT_SHADOWS.md, "RT lamp bounce"). A
// consumer of RtAccel: it path-traces the scene's lighting (direct and bounced light,
// reflections, water, volumetric fog). It writes the game's light targets before the composite
// (PS 8650418f) multiplies the diffuse light by the albedo. The lamps come from the hooked
// tiled light shaders' constant buffers (RtLampPass), collected as the light pass is recorded.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/renderer_vulkan/rt_accel.h"
#include "video_core/renderer_vulkan/rt_mesh_marks.h"
#include "video_core/renderer_vulkan/rt_area_lights.h"
#include "video_core/renderer_vulkan/rt_lamp_marks.h"
#include "video_core/renderer_vulkan/rt_game_wind.h"
#include "video_core/renderer_vulkan/rt_mist_levels.h"
#include "video_core/renderer_vulkan/rt_game_lights.h"
#include "video_core/renderer_vulkan/rt_placed_lights.h"
#include "video_core/renderer_vulkan/rt_scene_image.h"
#include "video_core/renderer_vulkan/rt_sprite_bursts.h"
#include "video_core/renderer_vulkan/rt_sprite_lights.h"
#include "video_core/renderer_vulkan/rt_tuning.h"
#include "video_core/renderer_vulkan/rt_sprite_spots.h"
#include "video_core/renderer_vulkan/rt_sprite_marks.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

VK_DEFINE_HANDLE(VmaAllocation)

namespace BbSettings {
struct PostGrade;
enum class LightSampling;
}

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class ObjectMotion;
class RtAlphaTextures;
class Scheduler;
class Runtime;
struct RtBuffer;
#ifdef BB_NRD
class RtNrdPass;
#endif

class RtBounce {
public:
    RtBounce(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
             Runtime& runtime);
    ~RtBounce();

    /// Describes a geometry cache entry for the probes' logs (RtGeometryCache::Describe). Set by
    /// the rasterizer.
    std::function<std::string(u32)> describe_entry;
    /// Lists the cache entries whose box nearly touches a world point, with their status flags
    /// (RtGeometryCache::DescribeAt), for the path probe. Set by the rasterizer.
    std::function<std::string(const std::array<float, 3>&)> describe_point;
    /// The probe's ray walk (RtGeometryCache::DescribeRay), given an origin and a direction.
    std::function<std::string(const std::array<float, 3>&, const std::array<float, 3>&)>
        describe_ray;

    /// The game's composite: diffuse light x albedo (G-buffer 2) into the scene colour.
    static constexpr u32 CompositeShader = 0x8650418fu;
    /// The ambient pass. Its first target is the diffuse light, which the light pass adds to.
    static constexpr u32 AmbientShader = 0x3fe9e964u;
    /// The game's screen-space sun shafts: a half-size mask of the sun's disc against the
    /// depth, then two radial blurs toward the sun's screen position, added to the scene
    /// colour. Skipped with "Hide the game's sun shafts".
    static constexpr u32 SunShaftMaskShader = 0x7fdd54e1u;
    static constexpr u32 SunShaftRaysShader = 0xe55e45ebu;
    /// The game's copy of the finished HDR picture (the scene colour after fog and transparent
    /// draws) before the post passes (docs/RT_SHADOWS.md, "Light from the picture").
    static constexpr u32 SceneCopyShader = 0xccbf44a6u;
    /// The game's final combine (composite + specular + G-buffer 6, fog): the picture before
    /// the transparent effects (docs/RT_SHADOWS.md, "Lamps off screen").
    static constexpr u32 CombineShader = 0x32e47788u;
    /// The game's forward water, as in the sewer (docs/RT_SHADOWS.md, "The water surface path
    /// traced"). With WaterSurface() the pipeline cache compiles rt_water_surface.frag in its
    /// place and ShadeWaterSurface runs after its draws.
    static constexpr u32 WaterShader = 0xe3021062u;
    /// The same shader with one more normal map blended into its ripples (the Research Hall's
    /// pools). Replaced by rt_water_surface_c308.frag.
    static constexpr u32 PoolWaterShader = 0xc3080cd2u;
    [[nodiscard]] static constexpr bool IsWaterShader(u32 hash) noexcept {
        return hash == WaterShader || hash == PoolWaterShader;
    }
    /// A layer the game draws under its forward water after the lighting (the Hunter's
    /// Nightmare's blood, a blended sheet over the lake's bed). The ray that shows the traced
    /// water's bed cannot see it. Under path tracing its draws add their alpha to the picture's,
    /// CopyWaterLayer keeps the picture before and after them, and ShadeWaterSurface lays the
    /// layer's colour and opacity, lit by path tracing, over the traced bed.
    static constexpr u32 WaterLayerShader = 0xa28d2a7au;
    /// The game's ribbon vertex shaders (trails of weapon swings and bullets; NoteStreaks) and
    /// the fingerprint of the bullet streak's texture (the pistol's and the pellets').
    [[nodiscard]] static constexpr bool StreakVertexShader(u32 hash) noexcept {
        return hash == 0x0934da13u || hash == 0x4d803411u;
    }
    static constexpr u64 StreakTexture = 0xa58424180961c066ull;
    /// The game's spark vertex shader: a shot's sparks at its muzzle and its hit (NoteGunfire).
    static constexpr u32 SparkVertexShader = 0xdf0f1658u;
    /// Whether the game's water shader is replaced by the path-traced water surface's: rt_water
    /// and rt_reflect at the start. Read once, because the replacement is compiled once.
    static bool WaterSurface();
    /// Whether the replaced water is shaded now. Off (rt_water or rt_reflect switched off while
    /// the game runs): water draws use the game's own shader.
    static bool WaterSurfaceShown();
    /// The game's particle pixel shaders (docs/RT_SHADOWS.md, "Smoke and mist lit by path
    /// tracing"): texture x vertex colour x a constant, soft against the depth, fogged, unlit.
    /// The pipeline cache compiles them with Shader::ParticleLight's epilogue and
    /// ParticleLightMode picks the mode per draw. They are the shaders whose effect blend
    /// switch (constant 95) is 2, less the four that read a screen copy (distortion).
    [[nodiscard]] static bool ParticleShader(u32 hash) noexcept {
        switch (hash) {
        case 0x2e86d610u: case 0x44a82ffbu: case 0x5e224cb6u: case 0x71c96598u:
        case 0x832cdf8du: case 0x898dabb3u: case 0xab4e5342u: case 0xc575bc29u:
        case 0xd729c469u: case 0xfe0f39bfu:
            return true;
        default:
            return false;
        }
    }
    /// The single-texture additive layer drawn across openings, outside the particle passes.
    static constexpr u32 OverlayVS = 0xb28f5a56u, OverlayPS = 0xdda49e89u;
    /// The game's sun shadow mask PS (its target's alpha is the sun mask RtBaked reads) and the
    /// AO merge into the same target (RGB only). They mark the point in the frame between the
    /// G-buffer and the light pass.
    static constexpr u32 SunMaskShader = 0xf55643deu, AoMergeShader = 0xa291c498u;
    /// The game's AO upsample PS. Its target is the scene-size R8 AO image, which path tracing
    /// clears to 1 (no AO).
    static constexpr u32 AoUpsampleShader = 0xc45c51cbu;
    static constexpr u32 MaxLights = 256;
    /// Window lights in the scene at once; must match MaxWindowLights in rt_bounce.comp.
    static constexpr u32 MaxWindowLights = 32;
    // rt_bounce.comp's LampSet keeps one bit per slot in eight words (its MaxLamps).
    static_assert(MaxLights <= 256);
    /// Distinct light records kept per frame (NoteLights). A wide view can draw more than
    /// MaxLights; Record picks the ones to trace by their reach, not their draw order.
    static constexpr u32 MaxFrameLights = 512;
    /// The game's player light in Hunter's Dream (docs/RT_SHADOWS.md, "RT lamp shadows"): a
    /// grey fill light of radius 3.5 m that follows the camera at the player's head. Diffuse
    /// colour and k; the light is recognised by these values (Options::remove_player_light).
    static constexpr float PlayerLight[4] = {0.467128f, 0.467128f, 0.467128f, 0.0816327f};
    /// Radiance cache slots (88 MiB); must match CacheSlots in rt_bounce.comp. Dense foliage
    /// alone holds about a million patches, so a smaller table fills up and lookups slow down.
    static constexpr u32 CacheSlots = 1u << 21;
    /// An entry lives CacheLifetime frames without a lookup (rt_bounce.comp CACHE). Every 60
    /// frames the lifetime (Frame gi2.z) shortens while the table is over CacheFillHigh full
    /// and lengthens again below CacheFillLow. The CACHE pass costs about as much as it has
    /// live entries, so the table is kept at most a third full.
    static constexpr float CacheLifetime = 900.0f, CacheLifetimeMin = 60.0f;
    static constexpr double CacheFillHigh = 0.3, CacheFillLow = 0.2;
    /// The sky's light at Sky light 1 (light target units, per escaping ray), calibrated so
    /// that full RT GI matches the game's baked indirect light on floors, walls and ceilings.
    static constexpr std::array<float, 3> SkyLight{0.22f, 0.27f, 0.34f};

    /// The colour of the sky's light as the game's sky gives it, brightest channel 1: the sky
    /// map's light on an open up-facing surface from the last frame that used it, else
    /// SkyLight's. A sky mark's colour starts from it (RtSkyMarks).
    [[nodiscard]] std::array<float, 3> GameSkyColour() const;

    /// Why the bounce cannot run on this device (null: it can).
    [[nodiscard]] const char* Problem() const noexcept {
        return problem;
    }

    /// The last Record path-traced the lighting with path-traced highlights (FINAL PATH +
    /// FlagPathSpec). Both light targets are overwritten at every non-sky pixel, so the game's
    /// ambient and lamp draws can be skipped (docs/RT_SHADOWS.md, "The game's light passes
    /// skipped"). The sun pass is not covered: it draws the sky and the moon.
    [[nodiscard]] bool PathOwnsLighting() const noexcept {
        return path_owns_lighting;
    }
    /// The last Record's lamp counts: drawn in its frame, and known in the area (traced).
    [[nodiscard]] std::pair<u32, u32> Lamps() const noexcept {
        return {visible_lamps, u32(known_lamps.size())};
    }

    /// Starts a new frame with an empty light list.
    void OnFrameStart();
    /// A particle draw's sprite texture (Rasterizer::SpriteTextureOf): a fingerprint of its
    /// contents (0: none found) and its size.
    struct SpriteTexture {
        u64 key = 0;
        u32 width = 0, height = 0;
        bool overlay = false;
        bool indirect = false; ///< No CPU sprite list for wind, bursts or placed lights.
    };
    [[nodiscard]] bool TextureHidden(u64 key) const {
        return key && sprite_marks.Hidden(key);
    }
    /// Moves marks made under a texture's older fingerprint to its current one.
    void AdoptSpriteKey(u64 old_key, u64 key) {
        sprite_marks.Adopt(old_key, key);
    }
    /// A particle draw's mode (Shader::ParticleLight, PushData::motion_param) from its sprite
    /// texture's mark (RtSpriteMarks), with the texture's slot in the high bits. `covers`: the
    /// draw blends over what is behind it (smoke, dust, liquid) rather than adding to it
    /// (flames, sparks, glows). An unmarked sprite that covers is lit under
    /// Options::light_sprites. 0 for a sprite left as the game draws it, except under the
    /// menu's probe and the debug view, and 0 for every sprite until this frame's resolve has
    /// filled the light volume.
    [[nodiscard]] u32 ParticleLightMode(const SpriteTexture& texture, bool covers);
    [[nodiscard]] u32 IndirectParticleMode(const SpriteTexture& texture);
    [[nodiscard]] bool ParticleLightReady() const {
        return particle_ready && recorded && !problem;
    }
    /// Whether the game's wind carries sprites of this texture, so the wind is measured from
    /// them (RtGameWind): marked mist sheets, mist hints and relit smoke. The rasterizer reads
    /// such a draw's sprites (its NoteSpritePositions) and hands them to NoteWindSprites.
    [[nodiscard]] bool WindSprite(const SpriteTexture& texture) const noexcept {
        if (texture.key == 0) {
            return false;
        }
        // Lit, kept and bursts marks do not count: hit smoke, splashes and dust are thrown, not
        // carried.
        const RtSpriteMarks::Kind kind = sprite_marks.KindOf(texture.key);
        return kind == RtSpriteMarks::Kind::Mist || kind == RtSpriteMarks::Kind::Relit ||
               kind == RtSpriteMarks::Kind::Hint;
    }
    /// One wind sprite draw's sprites (world positions, in the draw's order).
    void NoteWindSprites(std::span<const RtGameWind::Vec3> positions) {
        game_wind.AddDraw(positions);
    }
    /// Whether sprites of this texture are marked mist hint: mist belongs at the height they
    /// float at (RtMistLevels). The rasterizer hands such a draw's sprites to NoteHintSprites.
    [[nodiscard]] bool HintSprite(const SpriteTexture& texture) const noexcept {
        return texture.key != 0 &&
               sprite_marks.KindOf(texture.key) == RtSpriteMarks::Kind::Hint;
    }
    /// One mist hint draw's sprites (world positions), in the area of the last Record.
    void NoteHintSprites(std::span<const RtMistLevels::Point> positions) {
        mist_levels.Observe(fog_options.area, positions);
        mist_hint_sprites += positions.size();
    }
    [[nodiscard]] bool FogPhysicsActive() const { return fog_options.PhysicsActive(); }

    /// A spark draw this frame (NoteGunfire): a spawn's position, or the sparks' centre and
    /// mean velocity.
    void NoteSparks(const std::array<float, 3>& at, const std::array<float, 3>& velocity,
                    bool spawn) {
        if (sparks_drawn.size() < 256) {
            sparks_drawn.push_back({at, velocity, spawn});
        }
    }
    /// A bullet's streak drawn this frame: its tail and head in world space (NoteStreaks).
    void NoteStreak(const std::array<float, 3>& tail, const std::array<float, 3>& head) {
        if (streaks_drawn.size() < StreaksMost) {
            streaks_drawn.push_back({tail, head});
        }
    }
    /// One sprite draw's sprites, of any texture: world positions and sizes (m). RtSpriteBursts
    /// finds the bursts among them; those of a texture marked for it punch the fog. Marked
    /// mist and mist hints are left out: their drifting sheets are the fog itself.
    void NoteBurstSprites(const SpriteTexture& texture,
                          std::span<const RtSpriteBursts::Point> positions,
                          std::span<const float> sizes, std::span<const float> glows = {}) {
        ++sprite_draws_read;
        const RtSpriteMarks::Kind kind = sprite_marks.KindOf(texture.key);
        if (kind != RtSpriteMarks::Kind::Mist && kind != RtSpriteMarks::Kind::Hint) {
            sprite_bursts.Observe({texture.key, texture.width, texture.height},
                                  sprite_marks.Bursts(texture.key), positions, sizes);
        }
        // Sprite lights track marked textures, and the probed ones so the menu can pick a fire.
        if (LightSpriteWanted(texture)) {
            sprite_lights.Observe({texture.key, texture.width, texture.height},
                                  sprite_marks.LightTexture(texture.key), positions, sizes, glows);
        }
    }
    /// Whether the texture is marked a light source.
    [[nodiscard]] bool LightSprite(const SpriteTexture& texture) const noexcept {
        return texture.key != 0 && sprite_marks.LightTexture(texture.key);
    }
    /// Whether the sprite lights need the texture's sprites: it is marked a light source, or
    /// it is under the menu's probe.
    [[nodiscard]] bool LightSpriteWanted(const SpriteTexture& texture) const noexcept {
        return texture.key != 0 &&
               (sprite_marks.LightTexture(texture.key) ||
                std::ranges::any_of(probed_sprites, [&](const ProbedSprite& p) {
                    return p.texture.key == texture.key;
                }));
    }
    /// One draw's sprites for the sprite lights only (a draw in the quad layout).
    void NoteLightSprites(const SpriteTexture& texture,
                          std::span<const RtSpriteLights::Point> positions,
                          std::span<const float> sizes, std::span<const float> glows) {
        sprite_lights.Observe({texture.key, texture.width, texture.height},
                              sprite_marks.LightTexture(texture.key), positions, sizes, glows);
    }
    /// Records that a light source texture was drawn in a layout that cannot be read, so the
    /// menu can say why the mark lights nothing.
    void NoteLightSpritesUnread(const SpriteTexture& texture) {
        if (!sprite_marks.LightTexture(texture.key)) {
            return;
        }
        const auto known = std::ranges::find(sprite_light_unread, texture.key,
                                             [](const auto& u) { return u.first; });
        if (known != sprite_light_unread.end()) {
            known->second = frame_index;
        } else if (sprite_light_unread.size() < 64) {
            sprite_light_unread.emplace_back(texture.key, frame_index);
        }
    }
    /// Counts a sprite draw in a layout the rasterizer cannot read (for the log).
    void NoteSpritesUnread() noexcept {
        ++sprite_draws_unread;
    }
    /// Frames since the start (Rasterizer::SpriteTextureOf dates its fingerprints by it).
    u32 FrameIndex() const noexcept {
        return frame_index;
    }
    /// A hooked light shader's lights (16 floats each, view space), as the draw is recorded.
    /// `family_b`: the shader is light family B, whose specular lobe and falloff differ
    /// (InfoPersistent::rt_lamp_family_b).
    void NoteLights(const float* records, u32 count, bool family_b);
    /// This frame's lamps so far (the light pass's) in world space: position, k = 1/radius^2,
    /// diffuse colour, 0. Leaves out the player light when `remove_player_light`, and black
    /// lights (light through leaves, RtFoliage).
    [[nodiscard]] std::vector<std::array<float, 8>> FrameLamps(const CameraMotion::View& view,
                                                               bool remove_player_light) const;

    struct Options {
        /// The G-buffer's object motion vectors (null: none). RT reflections use them to fetch
        /// their history on a surface that moves on its own.
        ObjectMotion* object_motion = nullptr;
        u32 bounces = 1;                 ///< hits per path (1-4)
        /// The lamps' shadow rays where several lamps reach one point. 0: every lamp in reach.
        /// 1: one lamp, picked by its unshadowed light (rt_bounce.comp PathDirect on directly
        /// seen surfaces; LampLight for bounce light, the radiance cache, reflections and the
        /// fog). 2: as 1, but no lamp shadow rays on directly seen surfaces (for measuring).
        u32 lamp_rays = 1;
        bool remove_player_light = true; ///< leave the game's player light out
        /// Characters inside a lamp's core shadow it where they face the lamp, as the arm does
        /// beside the hip lantern (rt_bounce.comp FlagCoreCharacters). Off: they never block.
        bool core_characters = true;
        /// Lit sprites (Shader::ParticleLight; textures marked relit or lit, and unmarked
        /// sprites under `light_sprites`) are scaled by the light where they float /
        /// `particle_reference`, at most `particle_largest`. `particle_debug` paints every
        /// sprite flat by its mark.
        float particle_reference = 0.04f;
        float particle_largest = 1.0f; ///< the largest scale (1: the lighting only darkens)
        float particle_light_colour = 0.1f; ///< how much of the light's colour they take (0-1)
        bool particle_debug = false;
        bool light_sprites = true;       ///< unmarked sprites that cover what is behind them
        bool hide_lamps = false;         ///< debug: no lamps
        // RT GI (docs/RT_SHADOWS.md, "GI and reflection modes").
        bool lamps = true;               ///< the lamps' bounce
        bool sun = false;                ///< the sun's bounce (colour from `sun_light`)
        bool sky = false;                ///< escaping rays bring the sky's light
        /// The sky's light by direction, read from the sky map (what the camera saw) and
        /// scaled to `sky_light` on an open up-facing surface. Otherwise the sky is uniform.
        bool sky_by_direction = true;
        std::array<float, 3> sun_direction{}; ///< toward the sun (world)
        float sun_brightness = 1.0f;          ///< scales the sun's light (from a sun mark)
        std::array<float, 3> sky_light{};     ///< the sky's light, light target units
        /// The area's sky mark (RtSkyMarks; docs/RT_SHADOWS.md, "Sky marks"). `sky_colour`
        /// replaces the colour of the game's sky light when `sky_colour_set`; brightest channel
        /// 1 keeps the game's level (rt_bounce.comp SkyTint). `sky_horizon` and `sky_overhead`
        /// are gains on the sky's light and the reflected sky, horizon to zenith (SkyShape).
        std::array<float, 3> sky_colour{1.0f, 1.0f, 1.0f};
        bool sky_colour_set = false;
        float sky_horizon = 1.0f, sky_overhead = 1.0f;
        vk::Buffer sun_light{};          ///< RtBaked::SunLight (null: no sun bounce)
        VideoCore::ImageId camera_classes{}; ///< current main sun pass's material class image
        u32 camera_class_count = 0;         ///< valid rows in its camera-light table
        /// RtGeometryCache::Generation: a new area empties the radiance cache.
        u64 cache_generation = 0;
        /// A mesh edit or a different set of active overrides changes cached lighting only.
        u64 mark_revision = 0;
        // Null during a mark transition. Search the whole screen until the next TLAS build.
        const Rt::GlassCoverage* glass_coverage = nullptr;
        /// The GI probe (`RT GI: probe` in the log): the menu's cursor over the frame, as a
        /// fraction of its size (negative: none).
        float probe_u = -1.0f, probe_v = -1.0f;
        /// Textures at ray hits (docs/RT_SHADOWS.md, "Textures at ray hits"): the geometry
        /// cache's surface table (RtGeometryCache::SurfaceTable) and the albedo array
        /// (RtAlbedoTextures) give off-screen hits their albedo (RtTuning::HitTextures).
        vk::Buffer surface_table{};
        vk::ImageView albedo_view{};
        vk::Sampler albedo_sampler{};
        /// The alpha test at ray hits (RtGeometryCache::AlphaTable, RtAlphaTextures) for capes,
        /// hair, lantern cages, curtains and foliage. Null: alpha-tested meshes are not hit.
        vk::Buffer alpha_table{};
        vk::ImageView alpha_view{};
        vk::Sampler alpha_sampler{};
#ifndef BB_PT_PUBLIC
        const RtGeometryCache* cutout_geometry{};
        const RtAlphaTextures* cutout_textures{};
#endif
        /// Characters' textures (RtDynamicGeometry): the first surface table row of this
        /// frame's animated draws, their count, and the dynamic index buffer's address.
        struct DynamicSurface {
            u32 row = 0, rows = 0;
            u64 indices = 0;
        } dynamic_surface{};
        /// Debug: the left half of the picture shows the textures' albedo, the right half the
        /// game's (rt_bounce.comp ALBEDO_DEBUG).
        bool albedo_debug = false;
        /// The G-buffer's normal (slot 0), gloss (slot 1) and specular colour (slot 3), and the
        /// specular light target (the ambient pass's target 1). `measure_material` measures
        /// them for the log (`RT reflect:` lines).
        VideoCore::ImageId normal{}, gloss{}, specular_colour{}, specular{};
        bool measure_material = false;
        /// RT reflections (docs/RT_SHADOWS.md, "RT reflections"), added into `specular`.
        bool reflect = false;
        float reflect_strength = 1.0f;
        /// Rays per cell on the glossiest surfaces (the menu's Reflection rays). The rougher
        /// tiers derive from it (BbSettings::ReflectRaysByTier; rt_bounce.comp ReflectRays).
        u32 reflect_rays = 4;
        bool extra_rough = false; ///< sample rougher reflections more often
        bool reflect_only = false; ///< debug: the picture shows the reflections alone
        bool stable_reflections = true; ///< filter resolved rough reflections across frames
        bool reflect_origins = false; ///< reconstruct ordinary reflection starts
        bool reject_self_floor = false; ///< debug: skip the camera's triangle in the floor search
        bool precise_ray_origins = false; ///< reconstruct the first diffuse bounce's start
        /// Scales the metals' reflections (rt_material.glsl Metalness), 0-1.
        float reflect_metal = 1.0f;
        /// Sharp highlights on metal (docs/RT_SHADOWS.md, "Sharp highlights"), 0-1; 0 leaves
        /// the game's materials as they are. Metals' gloss is lifted toward 1 (tighter highlight
        /// and reflection lobes; rt_material.glsl ShadedGloss) and, under the game's own
        /// formulas, their gloss^2 grazing Fresnel toward gloss. Applied in TRACE's specular,
        /// REFLECT and REFLECT_FINAL; the caller must hand the same amount to RtRrGuides::Record.
        float sharp_metal = 0.0f;
        bool show_glass = false; ///< debug: tint the TLAS's glass (RT reflections on)
        /// See-through glass: its draws are left out and its reflection covers what is behind.
        bool see_through = false;
        float glass_reflect = 1.0f; ///< scales see-through glass's reflection and highlights
        float glass_clear = 0.85f;  ///< the share of the light behind the glass let through
        /// Scales the pane's own texture over see-through glass. Its scuff marks scatter the
        /// soft reflection and dim what shows through, so the hidden draw's grime stays.
        float glass_grime = 0.3f;
        float mirror_reflect = 0.7f; ///< mirrors' reflectance (the game's mirror glass: 0.03)
        /// Glass and mirrors: one exact ray per pixel (full resolution, no history) instead of
        /// the half-resolution cells.
        bool sharp = true;
        /// Reflections path traced (docs/RT_SHADOWS.md, "Reflections path traced").
        /// `reflect_bounces`: the surfaces a reflection ray may follow; mirrors reflect it on,
        /// see-through panes let it through (1: it ends at its first hit).
        u32 reflect_bounces = 3;
        /// Flat pane thickness in metres. Zero uses the raster background for direct transmission.
        float glass_refraction = 0.004f;
        /// The menu's restart: clears everything the lighting keeps across frames (the radiance
        /// cache, the accumulated history, the captured pictures, eye adaptation). The same
        /// happens by itself after about 30 frames without a Record (a loading screen).
        bool restart = false;
        /// Path tracing (docs/RT_SHADOWS.md, "Path tracing"). Per scene pixel, the lamps' and
        /// the moon's direct light with soft shadows on the G-buffer's normal (`normal`) and
        /// one path for the indirect light, accumulated and filtered, replace the diffuse
        /// light. Record traces nothing while it is off.
        bool path = false;
        float moon_size = 1.0f; ///< the moon's angular diameter (degrees; a sun mark's size)
        /// Close bounces (docs/RT_SHADOWS.md, "Close bounces"): a path's hit within one cache
        /// patch takes its own direct light and the cache's bounced share (FlagCloseHits).
        bool close_bounces = true;
        /// Bounced light at half rate (docs/RT_SHADOWS.md, "Bounced light at half rate";
        /// FlagHalfBounce).
        bool half_bounce = true;
        bool extra_indirect = true; ///< trace a second bounce ray per radiance cache update
        /// Path-traced water (docs/RT_SHADOWS.md, "Water"; needs `reflect`). Meshes marked Water
        /// reflect and refract as water, and light fades with depth in it.
        /// `water_marked`: the TLAS's area has such meshes. Glossy upward-facing ground takes a
        /// per-pixel GGX-sampled reflection ray.
        bool water = false;
        bool water_marked = false;
        /// Leave the map's fill lights out (docs/RT_SHADOWS.md, "Fill lights"): they take no
        /// slot in the lamp table.
        bool remove_fill_lights = true;
        /// Volumetric fog (docs/RT_SHADOWS.md, "Volumetric fog"; ApplyFog, rt_bounce.comp
        /// FOG_VOLUME / FOG_APPLY): a procedural ground-hugging medium, lit per froxel by the
        /// mist light volume, the sun and the lamps, laid over the picture after the final
        /// combine. Its values come from the area's settings or the defaults (RtAreaFog).
        struct Fog {
            bool on = false;
            u32 quality = 4; ///< controls tile size and depth slice count
            bool reactive_mist = true; ///< marked mist can feed and be replaced by fog
            bool physics = true; ///< moving objects and impacts can disturb the fog
            u32 physics_area = 32; ///< width in metres at a fixed 25 cm cell spacing
            bool slow_offscreen_light = false;
            bool pair_near_layers = false;
            bool parallel_filter = false;
            [[nodiscard]] bool PhysicsActive() const {
                return on && physics && RtTuning::FogFlow > 0.0f;
            }
            float density = 0.015f; ///< extinction at the ground (1/m) of the Everywhere fog
            float puff_density = 0.4f; ///< extinction where the marked mist sprites are (1/m)
            float height = 3.0f;    ///< height over the ground (m) at which the density falls by e
            float wind = 0.5f;      ///< the noise's drift speed (m/s)
            float forward = 0.4f;   ///< Henyey-Greenstein g (the glow toward a light)
            /// The share of the scattering that glows toward lights; the rest scatters evenly
            /// (BbSettings::rt_fog_forward_share).
            float forward_share = 0.5f;
            float ambient = 1.0f, sun = 1.0f, lamps = 1.0f; ///< the three lights' strengths
            float distance = 64.0f; ///< the froxel grid's far plane (m)
            std::array<float, 3> colour{1.0f, 1.0f, 1.0f}; ///< the fog's albedo
            /// Moving fog can retain lighting longer than density to reduce shadow noise.
            bool light_held = RtTuning::FogLightHeld;
            /// A settled froxel takes a new sample every other frame (BbSettings::rt_fog_rest).
            bool rest = true;
            /// Seconds in which swept-away fog fills back in by a factor of e.
            float flow_refill = RtTuning::FogFlowRefill;
            /// Gusts, the air's own slow eddies (rt_bounce.comp FlowGust): 0-2, 0 off. Needs
            /// the flow on.
            float flow_gusts = RtTuning::FogFlowGusts;
            u32 view = 0;           ///< debug: 0 shaded, 1 the fog alone, 2 its density, 3 the
                                    ///< transmittance, 4 the far haze alone, 5 the air's flow
            /// Hide marked mist sprites while the fog replaces them.
            bool hide_sprites = RtTuning::FogHideSprites;
            /// Where the fog is: 0 everywhere, 1 only where the marked mist sprites float (their
            /// presence volume, fed by the particle shaders' splats), 2 both.
            u32 source = RtTuning::FogSource;
            /// Relit smoke (sprites of a texture marked relit) leaves fog of its own where
            /// it floats: this times its sprites' opacity per metre (0: none; 1: about as thick
            /// as the smoke itself).
            float smoke_amount = 0.0f;
            /// The brightness of a tinted window's beam in the fog, times the window's light
            /// slider (rt_bounce.comp WindowBeam, FogParams fog_c.w).
            float window_beam = 8.0f;
            /// Fine dust that only the window lights' beams light (1/m), on top of the fog's
            /// density (BbSettings::rt_fog_beam_dust).
            float beam_dust = 0.0f;
            /// The fog keeps to the shape of the game's mist sprites (docs/RT_SHADOWS.md, "Fog
            /// in the sprites' shape"; FOG_SHAPE). A cell's density comes from how much sprite
            /// the camera saw in it, scaled by `shape_fill` toward full (puff_density), and
            /// thins by e every `mist_height` m above the mist's bottom in its column (0: no
            /// limit). Needs a source with the sprites (1 or 2).
            bool shape = RtTuning::FogShape;
            float shape_fill = 1.0f;
            float mist_height = 0.0f;
            /// Scales the game's own distance and height fog (docs/RT_SHADOWS.md, "The game's
            /// own fog per area"): the amounts in its fog table, where the final combine binds
            /// it while the fog runs. 1: as the game draws it; 0: gone, only this fog is left.
            float game = 1.0f;
            /// The Everywhere fog close to the camera: its density times `near_amount` at
            /// the camera, easing back to 1 over `near_reach` m (rt_bounce.comp NearCurve).
            float near_amount = RtTuning::FogNearAmount, near_reach = RtTuning::FogNearReach;
            /// Scales the game's wind (RtGameWind), which the fog drifts with while it is
            /// measured. 0: `wind` only.
            float wind_follow = 1.0f;
            /// 0-1: the Everywhere fog gathered into smoke-like wisps (rt_bounce.comp FogSmoke).
            float detail = 0.0f;
            /// The wisps' style (rt_bounce.comp FogSmoke). WispSoft: bent by a plain noise.
            /// WispSwirled: bent along CurlNoise's flow. WispCurled: gradient noise bent by two
            /// curl flows, turning in place and moving with one wind (Fog wind along a fixed
            /// heading), carried by the air's grid too.
            u32 wisp_style = 0;
            static constexpr u32 WispSoft = 0, WispSwirled = 1, WispCurled = 2;
            /// 0-1: the mist kept to the sprites' shape and the mist hints' mist are gathered
            /// into the same wisps (FogSmoke inside their outline), at most `mist_detail_size`
            /// m across.
            float mist_detail = 0.0f;
            float mist_detail_size = 5.0f;
            /// The wisps' finer octaves as billows of Worley noise (FogSmoke's `billowy`).
            bool worley = false;
            /// 0-1: the wisps drawn out into thin strands (FogSmoke's `stringy`).
            float stringy = 0.0f;
            /// The ground mist (RtMistLevels; rt_bounce.comp MistMain): fog of `level_density`
            /// per metre (0: none) lying on the ground, whatever the source, the shape and the
            /// marked mist's settings. Sprites marked mist hint feed it to the ground under
            /// them, at the heights they were seen at in `area` plus `level_offset` m, toward
            /// `level_height` m deep. It flows downhill, gathers in low places, thins out about
            /// `level_reach` m from where it is fed and never stands above `level_height`.
            float level_density = 0.0f;
            float level_reach = 16.0f;
            float level_height = 1.0f;
            float level_offset = 0.0f;
            /// The hint sprites are left out of the picture while the ground mist runs.
            bool level_hide = RtTuning::FogLevelHide;
            /// Scales how hard the game's wind pushes the ground mist (MistMain; 0: not at all).
            float level_wind = 1.0f;
            /// How far a hint tile's mist follows the number of sprites the game keeps in it
            /// (RtMistLevels::Watch; 0: every tile with hint sprites feeds the same).
            float level_count = RtTuning::FogLevelCount;
            /// The factor by which the ground mist gets denser where it gathers, instead of
            /// standing deeper (rt_bounce.comp MistDensest; 1: no denser).
            float level_dense = 2.0f;
            /// The area the camera is in (the geometry cache's map; 0: not known, and no mist
            /// levels are learned). The mist hints' levels are kept per area.
            u32 area = 0;
            /// The far haze (docs/RT_SHADOWS.md, "Far haze"; FOG_APPLY's FarHaze): fog for the
            /// distance, by a formula per pixel. `density` (1/m; 0: none) applies from `start`
            /// m on at the haze's floor and below and thins by e every `height` m above (0:
            /// no limit). The floor is the world height `floor` (m) when `floor_set`, else the
            /// camera's height. At most `cover` of the picture is replaced, and `over_sky` of
            /// that where the sky shows. The sky, the sun and the area's long distance lights
            /// light it, each scaled by its strength.
            struct Far {
                float density = 0.0f, start = 60.0f, height = 25.0f, cover = 0.8f;
                float sky = 1.0f, sun = 1.0f, lights = 1.0f;
                std::array<float, 3> colour{1.0f, 1.0f, 1.0f};
                bool floor_set = false;
                float floor = 0.0f;
                float over_sky = 1.0f;
            } far_haze;
        } fog;
        /// Tinted windows (docs/RT_SHADOWS.md, "Tinted windows"): the TLAS's area has a mesh
        /// marked Tinted window. Light crosses such meshes tinted by their texture (the leaf
        /// code path, even with leaf_through 0) and REFLECT gives them a small reflection.
        bool windows_marked = false;
        /// Not metal (docs/RT_SHADOWS.md, "Not metal"): the TLAS's area has a mesh marked Not
        /// metal. The passes then look up the mesh at each pixel that counts as metal, and
        /// leave Sharp highlights and Metal reflections off the marked ones.
        bool not_metal_marked = false;
        /// Path-traced water reflections (docs/RT_SHADOWS.md, "Path-traced water reflections";
        /// with `water`): the pictures of the game's mirror views for its forward-drawn water
        /// (empty: none this frame). Each is overwritten with what its plane reflects, traced
        /// from the main view.
        struct Mirror {
            VideoCore::ImageId picture{};
            float plane_y = 0.0f;
            bool undrawn = false; ///< the game's view was not drawn ("Skip the game's water view")
        };
        std::vector<Mirror> mirrors;
        /// debug: 0 all, 1 direct only, 2 indirect only, 3 direct history, 4 specular only
        u32 path_view = 0;
        /// DLSS Ray Reconstruction denoises (docs/RT_SHADOWS.md, "DLSS Ray Reconstruction"):
        /// the raw per-pixel light is output without the accumulation and filter passes.
        bool path_raw = false;
#ifdef BB_NRD
        bool path_nrd = false; ///< enable diffuse NRD and allow the reflection comparison
#endif
        /// Light through leaves in path tracing (docs/RT_SHADOWS.md, "Leaves in path tracing"):
        /// the leaves' transmittance / albedo (0: leaves block light). `foliage_votes` and
        /// `mesh_marks`: the addresses of the opaque foliage votes and the mesh marks (0: none).
        float leaf_through = 0.0f;
        /// The path's bounce rays meet the world's foliage as solid cards, without the alpha
        /// test (docs/RT_SHADOWS.md, "Solid leaves for bounced light").
        bool foliage_solid = false;
        u64 foliage_votes = 0, mesh_marks = 0;
        /// RtAccel::RasterTableAddress: each entry's raster state, read by the hidden-layer
        /// tests at hits on a merged static BLAS (its instance carries RasterMerged).
        u64 entry_rasters = 0;
        /// The meshes marked Point light in the scene (RtMeshMarks::PointLights;
        /// docs/RT_SHADOWS.md, "Point lights"). They are merged and kept in the lamp table
        /// with the game's lamps while their meshes are present. The placed beams among them
        /// take window light slots instead.
        std::vector<RtMeshMarks::PointLightAt> point_lights;
        /// The tinted windows that shine by themselves (RtMeshMarks::WindowLights;
        /// docs/RT_SHADOWS.md, "Window lights"); up to MaxWindowLights beams light the scene.
        std::vector<RtMeshMarks::WindowLightAt> window_lights;
    };
    /// Before the composite draw (outside rendering): path-traces the frame's lighting into
    /// `diffuse`. Returns false (nothing recorded) when path tracing is off, an input is missing
    /// or does not fit, or there is nothing to light with (no lamps, sun or sky).
    bool Record(VideoCore::ImageId diffuse, VideoCore::ImageId albedo, VideoCore::ImageId depth,
                const CameraMotion::View& view, vk::AccelerationStructureKHR tlas,
                const Options& options);
    [[nodiscard]] BbSettings::LightSampling SamplingUsed() const { return sampling_used; }
#ifndef BB_PT_PUBLIC
    [[nodiscard]] int MainPipelineUsed() const { return main_pipeline_used; }
    [[nodiscard]] int ReflectionPipelineUsed() const { return reflection_pipeline_used; }
#endif
    bool ConsumeRrLobeTransition();
#ifndef BB_PT_PUBLIC
#ifdef BB_SHARC
    [[nodiscard]] bool SharcUsed() const { return sharc.active; }
    [[nodiscard]] const char* SharcProblem() const { return sharc.problem; }
    [[nodiscard]] bool SharedSharcUsed() const { return sharc.active && sharc.shared; }
#endif
#endif
#ifdef BB_NRD
    [[nodiscard]] bool NrdRan() const { return nrd_ran; }
    [[nodiscard]] bool NrdReflectionsRan() const { return nrd_reflections_ran; }
    [[nodiscard]] const char* NrdProblem() const { return nrd_problem; }
#endif
    /// Once the picture is finished (Rasterizer::OnSceneFinished at the upscale's trigger, else
    /// the draw after SceneCopyShader's; outside rendering): keeps one pixel of `scene` per
    /// cell with its distance for the next frame's rays (RtTuning::LightFromPicture), and
    /// updates the sky map that escaping reflection rays read. Needs this frame's Record.
    /// `eye_on`: eye adaptation follows the picture (off: its exposure eases back to 1).
    void CaptureScene(VideoCore::ImageId scene, VideoCore::ImageId depth, bool eye_on);
    /// After the final combine (the draw after CombineShader's, outside rendering): keeps the
    /// picture before the transparent effects, one pixel per cell, so the lamps' glow is
    /// learned from the effects alone (flames). Needs this frame's Record.
    void CapturePreEffects(VideoCore::ImageId scene);
    /// After the game's water draws (WaterShader, replaced when WaterSurface()): shades the
    /// water pixels they left in the picture by path tracing (rt_bounce.comp WATER_SURFACE).
    /// Needs this frame's Record with RT reflections. `albedo_guide`: Ray Reconstruction's
    /// diffuse albedo guide when its guides at the water pixels are the water's
    /// (RtRrGuides::PatchWater); the water's colour then joins the floor's albedo there and
    /// SpecularHitDistance becomes the water's. With a null image both stay the floor's.
    void ShadeWaterSurface(VideoCore::ImageId picture, const Dlss::Resource& albedo_guide);
#ifdef BB_PT_PUBLIC
    static constexpr vk::Format WaterColorFormat = vk::Format::eR32Sfloat;
#else
    static constexpr vk::Format WaterColorFormat = vk::Format::eR32G32B32A32Sfloat;
#endif
    vk::ImageView WaterColorAttachment(VideoCore::ImageId picture, bool eligible,
                                       u32 width, u32 height);
    void PrepareWaterColorDraw();
    /// Keeps the picture as it is before, or after, the game's layer draws under the water
    /// (WaterLayerShader), for ShadeWaterSurface later in the frame.
    bool CopyWaterLayer(VideoCore::ImageId picture, bool after);
    /// Capture the scene at the start of this batch, reusing an adjacent layer copy if possible.
    void CopyWaterShoreline(VideoCore::ImageId picture, bool after_layer_copied);
    /// The specular hit distance per scene pixel (R16F, General layout) for DLSS Ray
    /// Reconstruction (docs/RT_SHADOWS.md, "Ray Reconstruction: the specular hit distance"):
    /// the world distance from the pixel's surface to what its reflection shows, 65504 for the
    /// sky, 0 where no reflection ray stands for the pixel. Valid until the next Record; the
    /// image is null when this frame's Record traced no reflections.
    [[nodiscard]] Dlss::Resource SpecularHitDistance() const noexcept;
    /// Lights and integrates the volumetric fog over the finished HDR picture (Options::fog;
    /// rt_bounce.comp FOG_VOLUME, FOG_INTEGRATE, FOG_APPLY), after the sky dome, the water, the
    /// mist sprites and the effects. Called from Rasterizer::OnSceneFinished at the upscale's
    /// trigger, else at the game's scene copy draw. Needs this frame's Record with fog enabled.
    void ApplyFog(VideoCore::ImageId picture);
    /// The game's water draws left their raw surface on screen this frame (red/green: the
    /// ripple normal). Logs the reason (the rasterizer's or ShadeWaterSurface's), capped.
    void NoteWaterUnshaded(const char* reason);
    /// The final combine's fog table (buffer 0 of PS 32e47788: 6 vec4 rows per material class,
    /// GPU-written). The forward water draws after the combine, so the game's fog never covers
    /// the path-traced water and ShadeWaterSurface applies the table's analytic fog itself.
    /// Called at the combine's bind; copies the rows into an RT-owned buffer, because the ring
    /// offset need not be storage-aligned and the source buffer may not outlive the draw.
    /// Returns the buffer to bind in the table's place, or null for the game's own: the copy
    /// with its fog amounts times "The game's own fog" (ScaleGameFog), from offset 0, `bytes`
    /// long.
    vk::Buffer NoteFogTable(vk::Buffer buffer, u64 offset, u64 bytes);
    /// Scales the game's fog amounts at the next NoteFogTable (Options::Fog::game while the fog
    /// runs). The rasterizer sets 1 at frame start, Record the frame's value.
    void SetGameFogScale(float scale) {
        game_fog_scale = std::clamp(scale, 0.0f, 1.0f);
    }
    /// Before the game's post chain (bloom, tone mapping): lays the glare over the picture it
    /// reads (the scene copy's target) and applies the eye adaptation's exposure. `glare`: the
    /// share of the picture its wide blur replaces (0: none). False when the image does not fit.
    /// The optional scene grade runs last, leaving the captured lighting and exposure meter intact.
    bool ApplyExposure(VideoCore::ImageId picture, float glare, const BbSettings::PostGrade& grade);
    /// The contents of rt_bounce.comp's Frame buffer, in its layout.
    struct FrameData {
        std::array<float, 12> inv_view;
        std::array<float, 12> view;
        std::array<float, 4> proj;
        std::array<float, 12> prev_view;
        std::array<float, 4> prev_proj;
        std::array<float, 2> size, jitter;
        std::array<float, 2> prev_jitter, half_size;
        std::array<float, 4> params;
        std::array<float, 4> params2;
        u32 frame, test, flags, light_count; ///< test: path cost tests and origin options
        std::array<float, 4> sky; ///< rgb: the sky's light, w: ray length with the sky
        std::array<float, 4> sun; ///< xyz: toward the sun, w: shadow ray length
        std::array<float, 4> gi;  ///< x: albedo boost
        std::array<float, 12> scene_view; ///< the captured picture's world -> view rows
        std::array<float, 4> scene_proj;
        std::array<float, 4> scene_jitter; ///< xy: its viewport shift; zw: the GI probe's pixel
        std::array<u32, 4> dynamic_surface; ///< Options::dynamic_surface: row, rows, indices
        std::array<float, 4> gi2; ///< x: RtTuning::BounceColour, y: water clarity (m), z: the
                                  ///< cache lifetime (frames), w: the moon's angular radius
        /// x: Options::leaf_through. y: 0 disables lamp picking, 1 enables it, and a larger
        /// value also sets the developer indirect candidate target. z: lamp_rays.
        /// w: Options::foliage_solid.
        std::array<float, 4> leaf;
        std::array<u32, 4> leaf_buffers; ///< foliage votes, mesh marks addresses (lo, hi)
        /// The raster table's address (lo, hi); 1 when the area's Not metal marks matter
        /// (Options::not_metal_marked); the number of valid camera-light classes.
        std::array<u32, 4> entry_buffers;
        std::array<float, 4> sky_colour; ///< Options::sky_colour, 1 when set
        /// Horizon, overhead, sun brightness and packed bounce gains (zero at defaults).
        std::array<float, 4> sky_shape;
        /// Four vec4 per window light: its box's centre and its cache entry; the box's half
        /// extents and the light's reach (0: no light); the beam's direction and the tangent
        /// of its spread; its colour and force-direction flag. A placed beam uses its centre, -1,
        /// half-width axis (m), the reach; the beam, the spread; its colour, its half height.
        std::array<float, 16 * MaxWindowLights> window_lights;
        /// Rectangle normal and its dot product with the beam direction, zero for other beams.
        std::array<float, 4 * MaxWindowLights> beam_planes;
        /// Three vec4 per light: world position, k; diffuse colour, flags (1: fresh in its
        /// slot; 2: a young effect's light that gives no bounce light, KnownLamp::drawn_records
        /// < EffectSettled); specular colour, specular exponent scale.
        std::array<float, 12 * MaxLights> lights;
        /// Three vec4 per light, its shape (docs/RT_SHADOWS.md, "Area lights"; PanelShape);
        /// zero for a point lamp. An area light: its lit face's normal and 1/reach^2 of the
        /// reach from each point of it (the light's k above covers the whole rectangle), its
        /// half-width axis, its half-height axis (world m). A game lamp without its range
        /// uses the last row's z and w (rt_bounce.comp LampFalloff).
        std::array<float, 12 * MaxLights> lamp_shapes;
    };

private:
    struct Light {
        /// View position, k, diffuse colour, specular exponent scale, specular colour (the
        /// hooked record's floats 0-10).
        std::array<float, 11> record;
        bool family_b = false; ///< the light shader's family (its specular lobe)
        /// This frame's light draws (screen tiles) of each family that carried it. The
        /// families' diffuse falloffs differ (RtTuning::LampFalloff, LampFalloff in the shader).
        u32 draws_a = 0, draws_b = 0;
    };

    bool Reserve(u32 cells);
    bool ReserveFinalReflectionHistory(vk::DeviceSize bytes);
    /// Reserves path tracing's full-resolution buffers for `pixels` pixels.
    bool ReservePath(u32 pixels);
    void ReportLights(const FrameData& frame, u32 count);
    /// Writes Options::window_lights and the placed beams of Options::point_lights into the
    /// frame: the beams whose light is nearest the camera.
    void WriteWindowLights(FrameData& frame, const Options& options);
    u32 window_lights_told = ~0u; ///< the count last logged
    void ReportProbe(u32 x, u32 y);
    /// The path probe (rt_bounce.comp PathProbe): logs the probed pixel's shadow rays.
    void ReportPathProbe(u32 x, u32 y, const std::array<float, 3>& camera);
    /// The probe's log line on the game's fog at the probed point, by the final combine's
    /// formulas.
    void ReportGameFog(const std::array<float, 3>& point, const std::array<float, 3>& camera) const;
    void PublishGameFog() const;
    void ReportMaterial();
    void ReportReflectProbe(u32 x, u32 y);
    struct WaterProbe;
    WaterProbe ProbedWater() const;
    void TraceWaterProbe() const;

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    /// The game's scene targets as the passes bind them: the live path's reduced proxies or
    /// the native images (docs/RT_SHADOWS.md, "RT at the scene's size").
    RtSceneImages scene_images;
    const char* problem = nullptr;
    vk::UniqueDescriptorSetLayout temporal_layout, blur_layout, capture_layout, eye_layout,
        apply_layout, cache_layout, cache_update_layout;
    vk::UniquePipelineLayout temporal_pipeline_layout, blur_pipeline_layout,
        capture_pipeline_layout, eye_pipeline_layout, apply_pipeline_layout,
        cache_pipeline_layout, cache_update_pipeline_layout;
    vk::UniquePipeline temporal_pipeline, blur_pipeline, capture_pipeline, eye_pipeline,
        apply_pipeline, cache_pipeline, cache_update_pipeline;
    std::unique_ptr<RtBuffer> frame_buffer;
    std::unique_ptr<RtBuffer> no_sun_light; ///< zeros: bound when there is no sun colour
    std::unique_ptr<RtBuffer> scene;            ///< vec4 per cell: the picture, its distance
    std::unique_ptr<RtBuffer> scene_full; ///< uvec2 per pixel: the picture, its distance (halfs)
    std::unique_ptr<RtBuffer> stats;            ///< u32 words the shader writes, read back (log)
    /// The light volume for smoke and mist (Shader::ParticleLight::address; rt_bounce.comp
    /// FINAL PATH, PARTICLE_VOLUME): a header, two light halves written in turn, and the
    /// frame's samples. Made at start because the shaders embed its address. 1 m cells, 96 x
    /// 32 x 96 around the camera, from 12 m below it to 20 m above.
    std::unique_ptr<RtBuffer> particle_grid;
    static constexpr std::array<u32, 3> VolumeCells{96, 32, 96};
    static constexpr u32 VolumeCount = VolumeCells[0] * VolumeCells[1] * VolumeCells[2];
    static constexpr float VolumeCellSize = 1.0f;
    static constexpr u64 VolumeHalfBytes = u64(VolumeCount) * 16; ///< also the samples' size
    /// The mist sprites' presence, which tells the volumetric fog where they float
    /// (ParticleLight::ModeSplat). After the light halves and samples come the splat samples
    /// (a uvec4 per cell), then two presence halves (a float per cell).
    static constexpr u64 VolumeHeaderBytes = 288; ///< Shader::ParticleLight::HeaderBytes (asserted)
    static constexpr u64 PresenceSamplesOffset = VolumeHeaderBytes + 3 * VolumeHalfBytes;
    static constexpr u64 PresenceHalfBytes = u64(VolumeCount) * 4;
    static constexpr u64 PresenceHalvesOffset = PresenceSamplesOffset + VolumeHalfBytes;
    /// Relit smoke's fog (rt_bounce.comp FOG_SHAPE's relit_after): after the presence halves,
    /// two halves of its own (a float per cell, its sprites' opacity per metre).
    static constexpr u64 RelitFogHalvesOffset = PresenceHalvesOffset + 2 * PresenceHalfBytes;
    /// Relit smoke's froxel marks (Shader::ParticleLight::froxel_marks_address): after those
    /// halves, a u32 per froxel of the fog's grid.
    static constexpr u64 FroxelMarksOffset = RelitFogHalvesOffset + 2 * PresenceHalfBytes;
    static constexpr u64 FroxelMarkCapacity = 1ull << 21; ///< ParticleLight's (asserted)
    static constexpr u64 FroxelMarksBytes = FroxelMarkCapacity * 4;
    // Indirect particles only expose positions in the shader. One bit per occupied cell
    // keeps a large sprite from teaching the mist map once per covered pixel.
    static constexpr u64 HintCellsOffset = FroxelMarksOffset + FroxelMarksBytes;
    static constexpr u64 HintCellsBytes = VolumeCount / 32 * sizeof(u32);
    // Keep the mean light count and sum after the existing volume and hint fields.
    static constexpr u64 SceneLightCountersOffset = HintCellsOffset + HintCellsBytes;
    static constexpr u64 SceneLightCountersBytes = 2 * sizeof(u32);
    static constexpr u64 ParticleGridBytes = SceneLightCountersOffset + SceneLightCountersBytes;
    std::unique_ptr<RtBuffer> hint_readback;
    bool hint_cells_written = false;
    bool hint_read_pending = false;
    u64 hint_read_tick = 0;
    u64 hint_read_generation = 0;
    u32 hint_read_area = 0;
    std::array<float, 3> hint_read_window{};
    void UpdateIndirectHints(vk::CommandBuffer cmdbuf, const Options& options);
    bool fog_sprites_splat = false; ///< Options::fog on with a sprite source: mist splats
    bool fog_relit_splat = false;   ///< Options::fog on with a relit fog amount: relit splats
    bool particle_ready = false;   ///< this frame's resolve ran: the particle draws read it
    bool light_sprites = false;    ///< Options::light_sprites
    bool particle_debug = false;   ///< Options::particle_debug
    bool particle_probing = false; ///< the menu's probe is armed: unmarked sprites report
    bool particle_cleared = false; ///< zero-filled (first use, a new area)
    u64 particle_generation = 0;   ///< Options::cache_generation at the clear
    u32 particle_half = 0;         ///< the half the last resolve wrote
    u64 particle_resolves = 0;     ///< PARTICLE_VOLUME dispatches (FOG_SHAPE's history check)
    bool particle_previous_valid = false;
    std::array<float, 3> particle_previous{}; ///< the last resolve's first cell
    float particle_mean = -1.0f;   ///< the scene's mean light (samples; < 0: none yet), logged
    u32 particle_log_frames = 0;
    u32 smoke_probe_frames = 0; ///< frames since the last `RT smoke probe:` line
    /// The sprite textures drawn at the probed pixel, for the menu's list, in the order
    /// first seen. A texture keeps its row; it is dropped ProbedSpriteHold records after it
    /// was last drawn there, and never while the cursor is over the menu.
    struct ProbedSprite {
        SpriteTexture texture;
        u64 seen = 0; ///< records
    };
    static constexpr u64 ProbedSpriteHold = 90;
    std::vector<ProbedSprite> probed_sprites;
    /// Takes the probe's slot set (and clears it) and its last drawn texture into
    /// probed_sprites, and publishes the list with each texture's mark to the menu.
    void PublishProbedSprites(u32* stats_words, const SpriteTexture& last_drawn);
    /// The texture a particle draw's slot refers to (a mist mark's index, else
    /// sprite_slots). Empty if the slot is unused.
    [[nodiscard]] SpriteTexture SpriteTextureOfSlot(u32 slot) const;
    [[nodiscard]] u32 WithTextureSlot(const SpriteTexture& texture, u32 mode, bool mist);
    std::array<u64, RtSpriteMarks::Most> indirect_mist_keys{};
    /// Sprite lights (docs/RT_SHADOWS.md, "Sprite lights"): the fires among the sprites of
    /// light source textures. Record adds a lamp for each (sprite_lamps).
    RtSpriteLights sprite_lights;
    RtSpriteLights::Camera sprite_camera; ///< the last Record's camera
    /// Where the game's files put fires: sources are placed there ahead of their sprites.
    RtSpriteSpots sprite_spots;
    /// Marks a texture a light source, at the menu's request: texture-wide, or (`place`) the
    /// fire under the probe in `area`. `tint` is the probed sprite colour, or zero if unknown.
    void MarkSpriteLight(const SpriteTexture& texture, bool place, u32 area,
                         const std::array<float, 3>& tint);
    /// Removes the place mark under the probe.
    void UnmarkSpriteLightPlace(u64 key, u32 area);
    /// Range of the sprite lights' flicker since the last log report.
    float sprite_light_dimmest = 1.0f, sprite_light_brightest = 1.0f;
    /// Lowest flicker since the last report: the sprites' own and the replaced game lamp's.
    float sprite_light_own_low = 1.0f, sprite_light_game_low = 1.0f;
    u32 sprite_light_lines = 0;       ///< source lines logged (capped)
    u64 sprite_light_next_report = 0; ///< record of the next log report
    /// Light source textures drawn in an unreadable layout, with the frame last seen.
    std::vector<std::pair<u64, u32>> sprite_light_unread;
    /// The radiance cache, made on first use. cache_keys: the key's checksum per slot.
    /// cache_entries: two uvec4 per slot, then a uvec2 per slot for the bounced share of its
    /// light (rt_bounce.comp CacheIndirectBase). The lighting comparison fits its
    /// adjusted direct light in the validity word and the unused fourth half of the share.
    std::unique_ptr<RtBuffer> cache_keys, cache_entries;
    /// The entries due an update this frame (rt_bounce.comp CacheDue): the scan lists them and
    /// the update pass is dispatched indirectly over the list.
    std::unique_ptr<RtBuffer> cache_due;
    static constexpr u64 CacheDueBytes = (4ull + CacheSlots) * sizeof(u32);
    std::unique_ptr<RtBuffer> eye; ///< Startup fade brightness followed by the Automatic camera state.
    std::unique_ptr<RtBuffer> exposure_histogram;
    std::unique_ptr<RtBuffer> local_exposure_grid;
    u64 local_exposure_grid_bytes = 0;
    u64 local_exposure_failed_bytes = 0;
    bool local_exposure_reported = false;
    std::unique_ptr<RtBuffer> local_exposure_readback;
    std::array<float, 2> local_exposure_probe_uv{-1.0f, -1.0f};
    std::array<u32, 2> local_exposure_probe_pixel{};
    float local_exposure_probe_strength = 0.0f;
    u64 local_exposure_probe_tick = 0;
    bool local_exposure_probe_pending = false;
    std::unique_ptr<RtBuffer> eye_partials;     ///< vec2 per capture workgroup: log2 sum, count
    u64 capacity = 0;                           ///< cells in each buffer

    std::vector<Light> lights; ///< this frame's, distinct
    /// A game lamp's brightness within this range of its average is flicker. Outside it the
    /// game is fading or switching the lamp, and a sprite light takes no flicker from it for
    /// the next FlickerSteadies records.
    static constexpr float FlickerLeast = 0.65f, FlickerMost = 1.5f;
    static constexpr u64 FlickerSteadies = 30;
    /// Every lamp seen in this area, in world space, kept while off screen (docs/RT_SHADOWS.md,
    /// "Lamps off screen"). The game draws only the lamps whose light reaches the screen, so
    /// without this a lamp behind the camera would go dark. A slot's index is its lamp's glow
    /// (LampGlow) index.
    struct KnownLamp {
        std::array<float, 4> position_k; ///< world position, k = 1/radius^2
        std::array<float, 3> colour;     ///< the last seen (flames flicker)
        /// The flicker's running average: what the lamp shines with while off screen. Its
        /// last colour alone is a random instant of the flicker, often a bright peak.
        std::array<float, 3> colour_avg{};
        /// The brightest its colour's strongest channel has been since it was first drawn, or
        /// drawn again after being forgotten (kept after a drop). The key of an Alike edit.
        float peak = 0.0f;
        /// Specular colour; specular exponent scale, negated for a family-B light shader
        /// (rt_bounce.comp SpecLobe).
        std::array<float, 4> specular{};
        /// Ever seen drawn by a family-B light shader (sticky: a lamp drawn by both keeps B).
        bool family_b = false;
        bool family_a = false; ///< ever seen drawn by a family-A light shader (sticky)
        u64 draws_a = 0, draws_b = 0; ///< its light draws of each family so far, for the log
        u64 last_seen = 0;               ///< records
        u64 changed_at = 0;              ///< records: its brightness last left the flicker range
        u64 previous_seen = 0;           ///< records: the draw before last_seen (0: none)
        bool fresh = true;               ///< new in its slot: its glow starts over
        /// Frames in a row the lamp's position was on screen yet the game did not draw it: a
        /// moved or carried light has left this spot, and the copy is dropped.
        u32 unseen_on_screen = 0;
        /// Ever followed from one spot to another (a carried torch or lantern). Such a lamp
        /// fades out once the game stops drawing it instead of staying where it was last seen.
        bool moving = false;
        bool swayed = false; ///< ever SwayedFromAnchor from where it was first seen
        bool held_told = false; ///< logged as held by a sprite light
        std::array<float, 3> game_position{}; ///< where the game last drew it (see LampPosition)
        std::array<float, 3> game_step{};     ///< the game's last move of it in one frame (m)
        u32 game_position_repeats = 0;        ///< frames in a row that position has not changed
        std::array<float, 4> anchor{}; ///< where it was first seen (w unused)
        // The lamp life log (docs/RT_SHADOWS.md, "Floating lights"):
        u32 id = 0;          ///< unique this session (a slot takes new lamps; a revival keeps it)
        u64 first_seen = 0;  ///< records
        u64 drawn_records = 0; ///< records the game drew it in
        u64 dropped_at = 0;  ///< records; 0: not dropped (forget)
        const char* drop_reason = nullptr;
        bool gap_logged = false;    ///< the game stopped drawing it with its light in view
        u64 gap_from = 0;           ///< records: its last draw before that gap
        float last_distance = 0.0f; ///< m from the camera at its last draw
        bool last_in_view = false;  ///< its light's sphere in the view at its last draw
        int placed = -1;            ///< RtPlacedLights' light at its position, -1: none
        u32 placed_version = ~0u;   ///< the table `placed` was looked up in
        int edit = -1;              ///< RtLampMarks' edit at its position, -1: none
        u32 edit_version = ~0u;     ///< the table `edit` was looked up in
        /// The flicker average's hue (RtLampMarks::Hue) at the last draw, kept after a drop.
        /// With the radius and the family it is an effect light's shape, the key of its edit.
        std::array<float, 3> hue{};
        /// A lamp of meshes marked Point light (Options::point_lights), not the game's. It
        /// counts as seen every record its meshes are in the scene and is forgotten when they
        /// are not. `members`: its marked meshes (merged within MeshLightMerge). `mesh_entry`:
        /// the first one's cache entry, for the log.
        bool mesh = false;
        u32 members = 0, mesh_entry = 0;
        bool user_placed = false; ///< mesh: a light placed in the menu (on mesh_entry), not a mark
        int placed_id = -1;       ///< user_placed: its menu id (RtAreaLights), for the markers
        /// user_placed: a long distance light (no mesh, no glow of its own). `key`: one of
        /// the first RtAreaLights::DistantMax of them, which keep their slots (take_slot).
        bool distant = false, key = false;
        /// user_placed: an area light's shape (FrameData::lamp_shapes; zero: a point light).
        std::array<float, 12> shape{};
        /// A sprite light, identified by its source's id.
        bool sprite = false;
        bool fixed_candle = false;
        u32 sprite_id = 0;
        /// A game lamp: the share of its light (0-1) replaced by a sprite light this record.
        float replaced = 0.0f;
        /// Gunshots punch the fog (FogPunch): records drawn since it was last new or drawn
        /// again after a drop, and whether that onset punched the fog.
        u64 run_draws = 0;
        bool punched = false;
        bool blast = false; ///< that onset was a blast's (BlastWidest), not a flash's
        /// Made from the game's own light list (RtGameLights) and not drawn by the game so far:
        /// it shines with the list's colour. `list_address`: the game's object.
        bool listed = false;
        u64 list_address = 0;
        u32 list_in_view = 0; ///< listed: records in a row its light was in view, not drawn
        /// `list_known`: a light of the game's list has been at its position.
        /// `list_missing`: list reads in a row without one there.
        bool list_known = false;
        u32 list_missing = 0;
        float list_pulse = 1.0f; ///< that light's current pulse (0-1)
        /// Dropped while listed for a reason that is not the game's (far away, the setting
        /// off): its spot may be lit from the list again.
        bool list_free = false;
    };
    /// Gunshots punch the fog (docs/RT_SHADOWS.md, "Gunshots punch the fog"; rt_bounce.comp
    /// FlowPunch, fog_punch). The game's own events are not hooked, so a shot is known by its
    /// light. A flash is a light no map file places that the game starts to draw bright this
    /// record (new, or drawn again after a drop): a gun's muzzle flash, its hit at a wall,
    /// sparks. It is not a flash at a spot where such a light stayed lit longer than a flash
    /// (steady_spots), nor when many other lights start at once (a load, a turn into a room).
    /// A burst of sprites punches the fog too (NoteBursts; RtSpriteBursts), with a ball as
    /// wide as the burst and no light. Bursts that start at a young punch join it as one
    /// impact (a slam's dust, a weapon's flash and sparks): its ball grows, eased, to hold
    /// them, so the fog is shoved once and smoothly.
    struct FogPunch {
        std::array<float, 3> at{};   ///< where the flash was first drawn (world)
        std::array<float, 3> to{};   ///< paired: its hit's flash, the channel's other end
        std::array<float, 3> push{}; ///< a hit: the shot's direction (unit; 0: none known)
        std::array<float, 3> tint{}; ///< its colour divided by its strongest channel
        float radius = 0.0f;         ///< its light's radius (m)
        float strength = 0.0f;       ///< its colour's strongest channel at its first draw
        /// What it punches with: its own strength and radius, or for a hit its muzzle flash's.
        float strength_used = 0.0f, radius_used = 0.0f;
        /// Its ball's radius at setting 1 (m): FlashBall of a flash's light, or a burst's own
        /// size, grown to hold the bursts that joined it. Centred at `ball_at`.
        float ball = 0.0f;
        std::array<float, 3> ball_at{};
        /// The ball as shown: eased toward `ball` and `ball_at` (0: not yet shown).
        float shown = 0.0f;
        std::array<float, 3> shown_at{};
        /// What the flow was last sent (ApplyFog): the shown radius, and when.
        float sent_radius = 0.0f;
        std::chrono::steady_clock::time_point sent_at{};
        /// When it was first drawn, when its hit was paired, and when its ball last grew.
        std::chrono::steady_clock::time_point born{}, paired_at{}, grown{};
        u64 record = 0;              ///< records at its first draw
        u32 lamp_id = 0;
        bool paired = false;         ///< a muzzle flash whose hit was seen: `to` is set
        bool hit = false;            ///< the hit of a muzzle flash before it
        bool blast = false;          ///< a blast (a Molotov's burst): no pair, an updraught
        bool burst = false;          ///< a burst of sprites whose strength uses RtTuning::FogFlowBursts
        u32 burst_id = 0;            ///< a burst's id (RtSpriteBursts::Punch::burst)
        std::vector<u32> joined;     ///< the bursts that joined it (their ids)
        bool sent = false;           ///< ApplyFog has sent it to the flow (sent_radius, sent_at)
        /// A muzzle flash whose bullet's streak is seen (NoteStreaks): its channel runs from
        /// `at` to the streak's head as it flies, also for a shot that hits nothing.
        bool streak = false, streak_ended = false;
        std::array<float, 3> streak_head{}, streak_tail{};
        std::array<float, 3> streak_sent{}; ///< the head when the flow was last sent it
        std::chrono::steady_clock::time_point streak_seen{};
        u32 streak_frames = 0;
        /// A fast-firing gun's fire (NoteGunfire): one channel from `at` (its muzzle) to `to`
        /// (its latest shot's end), its push restarted at each shot (`paired_at`).
        bool gunfire = false;
        u32 gun_shots = 0, gun_hits = 0;
        /// A light that flies (NoteProjectiles). Its path starts at `at`; streak_head and
        /// streak_sent hold its head and the head last sent, streak_seen its last move.
        bool projectile = false;
    };
    /// A flash's ball radius at setting 1 (m), from the radius it punches with.
    [[nodiscard]] static float FlashBall(float radius_used) noexcept {
        return std::clamp(0.75f * radius_used, 0.5f, 2.0f);
    }
    std::vector<FogPunch> fog_punches; ///< those of the last FogPunchKeep seconds, oldest first
    /// Where unplaced lights stayed lit FlashLongest records in a row, in this area. The
    /// table's dead slots are reused, so a steady light drawn again is often a new lamp.
    std::vector<std::array<float, 3>> steady_spots;
    /// A flash's strongest colour channel is at least this at its first draw. Muzzle flashes,
    /// their hits and sparks start at 5-13; torches, candles and lanterns at 0.5-4.
    static constexpr float FlashBrightest = 4.5f;
    /// A flash's light reaches this far at most (m). The guns' flashes, their hits and sparks
    /// have radii of 0.9-2.2; carried fires are wider.
    static constexpr float FlashWidest = 3.0f;
    /// A light drawn this many records in a row is no flash (flashes last 1-20).
    static constexpr u64 FlashLongest = 30;
    /// A flash within this distance (m) of a steady spot is that light drawn again.
    static constexpr float FlashSteadyNear = 0.5f;
    /// More onsets than this in one record mean a load or a turn into a lit room, not flashes.
    static constexpr u32 FlashCrowd = 4;
    /// Flashes farther than this from the camera (m) are beyond the flow's grid.
    static constexpr float FlashReach = 24.0f;
    /// A hit is a flash at most FlashPairWeaker times as strong as a muzzle flash, of its tint
    /// (each channel over the strongest within FlashPairTint), between FlashPairNearest and
    /// FlashPairFarthest m from it and at most FlashPairRecords records after it.
    static constexpr float FlashPairWeaker = 0.7f, FlashPairNearest = 1.5f,
                           FlashPairFarthest = 60.0f, FlashPairTint = 0.06f;
    /// A blast (docs/RT_SHADOWS.md, "Molotovs punch the fog"): the burst of something thrown.
    /// Its light is no flash: it reaches farther than FlashWidest, fades in from a faint first
    /// draw and stays lit longer than FlashLongest. A blast is the onset of an unplaced light
    /// that reaches BlastWidest m at most, has the guns' tint (BlastTint, within FlashPairTint
    /// a channel) and is at least BlastFaintest bright. It punches in full whatever its
    /// brightness, with an updraught (BlastLift of a hit's push; dropped where impacts push
    /// the fog sideways), and its spot counts as a steady light's only after BlastLongest
    /// records.
    static constexpr float BlastWidest = 6.0f, BlastFaintest = 0.1f, BlastLift = 0.5f;
    static constexpr std::array<float, 3> BlastTint{1.0f, 0.5f, 0.25f};
    static constexpr u64 BlastLongest = 90;
    static constexpr u64 FlashPairRecords = 45;
    static constexpr std::size_t SteadySpotsMost = 512;
    /// This record's flash detection, called from Record's lamp life loop: the onsets that
    /// pass its tests punch the fog.
    void NoteFlashes(const std::vector<size_t>& onsets, u32 onset_count,
                     const std::array<float, 4>& camera);
    /// Dust bursts punch the fog (docs/RT_SHADOWS.md, "Dust bursts punch the fog"): finds the
    /// bursts among the sprites the game draws (NoteBurstSprites).
    RtSpriteBursts sprite_bursts;
    std::chrono::steady_clock::time_point sprite_bursts_frame{}; ///< when its last frame ended
    /// Every frame: ends the bursts' frame (the sprites of the frame just drawn), adds the
    /// punches of the marked textures' bursts to fog_punches, drops the punches older than
    /// FogPunchKeep, and publishes the bursts that came and went to the menu.
    void NoteBursts();
    /// A bullet's streak (docs/RT_SHADOWS.md, "A shot's path from its streak"). The game draws
    /// it as a ribbon from the muzzle flash until the bullet stops, at a hit or in the air (no
    /// hit light then). A muzzle flash takes a streak whose tail starts within StreakFromFlash
    /// m of it, up to StreakFlashFor s after the flash. A streak continues one of the frame
    /// before whose head and tail are each within StreakStep m of its own, and it ends
    /// StreakGone s after its last draw. The draws of several pellets that fly together count
    /// as one streak, their muzzle flash's.
    static constexpr float StreakFromFlash = 1.5f, StreakFlashFor = 0.3f, StreakStep = 4.0f,
                           StreakGone = 0.15f;
    static constexpr size_t StreaksMost = 64;
    std::vector<std::array<std::array<float, 3>, 2>> streaks_drawn; ///< this frame's
    void NoteStreaks(std::chrono::steady_clock::time_point now);
    u32 fog_punch_streaks = 0, fog_punch_streaks_alone = 0; ///< for the log
    /// A fast-firing gun (docs/RT_SHADOWS.md, "A gatling's shots from its sparks"). Its tracer
    /// is a mesh placed by shader constants, but each shot spawns sparks (the game's spark
    /// shader): two draws at one spot at its muzzle, not yet moving, and a few frames later
    /// one where the bullet hit. A muzzle spawn within GunMuzzleNear m of one at most
    /// GunRepeatFor s earlier is a gun firing. A spawn GunHitNearest m or more from a muzzle
    /// spawn at most GunHitFor s earlier is the hit of the oldest such shot. A shot without a
    /// hit is taken to end GunMissLength m along the way its muzzle sparks fly. A gun's shots
    /// make one channel (gunfire), which ends GunIdle s after the last shot.
    static constexpr float GunMuzzleNear = 0.7f, GunRepeatFor = 0.3f, GunHitNearest = 1.0f,
                           GunHitFarthest = 60.0f, GunHitFor = 0.2f, GunMissLength = 12.0f,
                           GunIdle = 0.5f, GunStrength = 8.0f;
    struct SparkDraw {
        std::array<float, 3> at{};       ///< a spawn's position; else its sparks' centre
        std::array<float, 3> velocity{}; ///< its sparks' mean velocity (0: a spawn)
        bool spawn = false;
    };
    std::vector<SparkDraw> sparks_drawn; ///< this frame's
    struct GunShot {
        std::array<float, 3> muzzle{}, way{}; ///< `way`: its muzzle sparks' velocities, summed
        std::chrono::steady_clock::time_point at{};
        bool counted = false; ///< its muzzle was a gun firing (a spawn before it)
    };
    std::vector<GunShot> gun_shots;      ///< shots not yet ended (oldest first)
    struct GunMuzzle {
        std::array<float, 3> at{};
        std::chrono::steady_clock::time_point last{};
        u32 spawns = 0;
    };
    std::vector<GunMuzzle> gun_muzzles;  ///< the recent muzzle spawns
    void NoteGunfire(std::chrono::steady_clock::time_point now);
    /// A shot of a firing gun has ended, at its hit or GunMissLength on (NoteGunfire).
    void GunShotEnded(const GunShot& shot, const std::array<float, 3>& end, bool hit,
                      std::chrono::steady_clock::time_point now);
    u32 fog_gun_shots = 0, fog_gun_hits = 0, fog_gun_unaimed = 0; ///< for the log
    /// A light that flies, such as the Moonlight wave's (docs/RT_SHADOWS.md, "A flying light's
    /// path"): an effect's carried light that moves ProjectileStep m or more a record, both in
    /// the world and relative to the camera, for ProjectileSteps records in a row, each step
    /// within ProjectileStraight (cosine) of the one before, and that gets ProjectileReach m
    /// from where that run began. The two motion tests rule out a lamp the player carries,
    /// which moves with the camera, and a still lamp, which only seems to move while the
    /// camera does; the reach rules out a swung weapon's light. The fog takes a tube along
    /// its path, ProjectileTube times its light's radius wide (ProjectileTubeMost at most).
    static constexpr float ProjectileStep = 0.3f, ProjectileStraight = 0.95f,
                           ProjectileReach = 3.0f, ProjectileTube = 0.4f,
                           ProjectileTubeMost = 1.5f, ProjectileWidest = 4.0f;
    static constexpr u32 ProjectileSteps = 3;
    struct ProjectileTrack {
        u32 id = 0;                             ///< its lamp's id
        std::array<float, 3> last{}, from{}, way{};
        std::array<float, 3> camera{};          ///< the camera at `last`
        u64 record = 0;
        u32 steps = 0;
        bool flying = false;
    };
    std::vector<ProjectileTrack> projectile_tracks;
    void NoteProjectiles(const std::array<float, 4>& camera);
    u32 fog_projectiles = 0; ///< for the log
    /// For the log: sprite draws read and draws in an unreadable layout since the last line,
    /// burst punches made, `RT fog: burst` lines printed (capped).
    u64 sprite_draws_read = 0, sprite_draws_unread = 0;
    u32 fog_punch_bursts = 0, fog_burst_lines = 0;
    u32 fog_punch_joined = 0; ///< burst punches that joined a young punch instead
    /// For the log (`RT fog: flow` line): flashes that punched the fog; those of them that
    /// were hits paired with a muzzle flash; onsets left out for the crowd or for a steady
    /// spot; steady lights that punched it anyway (still lit FlashLongest records after their
    /// onset).
    u32 fog_punch_flashes = 0, fog_punch_paired = 0, fog_punch_crowded = 0,
        fog_punch_steady = 0, fog_punch_wrong = 0;
    /// Frames in which ApplyFog sent punches to the flow, and the punches' age when first
    /// sent (count; sum in seconds).
    u32 fog_punch_sent_frames = 0, fog_punch_first_sent = 0;
    float fog_punch_first_age = 0.0f;
    u32 fog_punch_lines = 0; ///< `RT fog: shot` lines printed (capped)
    /// Marked point lights (docs/RT_SHADOWS.md, "Point lights"). Copies closer than this (m)
    /// to the first of a group become one lamp, so a candle cluster or a candelabra of
    /// separate meshes is a few lamps, not dozens. Each lamp in reach costs every point a
    /// shadow ray.
    static constexpr float MeshLightMerge = 0.75f;
    /// A copy within this (m) of a light of the map's files, or of a lamp the game draws that
    /// does not move, is left to the game's light, so the light is not doubled.
    static constexpr float MeshLightNearGame = 1.0f;
    /// Two copies this close (m) are one mesh cached twice: it counts once.
    static constexpr float MeshLightSame = 0.05f;
    /// A point light's colour times intensity (RtMeshMarks::PointLightAt) is scaled by this.
    /// Intensity 1 with RtMeshMarks::CandleTint then gives the colour of the game's own candle
    /// lamps, 0.50 0.28 0.18.
    static constexpr float CandleBrightness = 0.5f;
    /// A sprite light without its range (RtTuning::LampNatural) falls off like a game lamp of
    /// this radius (m; the game's candle lamps have 5-6) times the square root of its fire's
    /// size scale. Its mark's reach is then unused.
    static constexpr float SpriteNaturalRadius = 6.0f;
    /// The merged point lights and the placed lights (MergePointLights), rebuilt when the input
    /// changes.
    struct MeshLamp {
        std::array<float, 4> world; ///< position, k = 1 / reach^2
        std::array<float, 3> colour;
        u32 members = 0, entry = 0;
        bool user_placed = false; ///< placed in the menu: kept as placed, never left to a game lamp
        int placed_id = -1;       ///< user_placed: its menu id (RtAreaLights), for the markers
        /// user_placed: a long distance light. `key`: one of the first RtAreaLights::DistantMax
        /// of them, which take a slot in the lamp table before every other lamp and keep it
        /// while they shine.
        bool distant = false, key = false;
        /// user_placed: an area light's shape (FrameData::lamp_shapes; zero: a point light).
        /// `world`'s k then covers the whole rectangle (its reach past its half diagonal).
        std::array<float, 12> shape{};
        /// A sprite light: the lamp of RtSpriteLights source `sprite_id`. `members` is its
        /// sprite count and `entry` the index of its mark. It replaces game lamps within
        /// SpriteReplaces() of the source's box by `share` (0-1, its fade).
        bool sprite = false;
        bool fixed_candle = false;
        u32 sprite_id = 0;
        std::array<float, 3> box_low{}, box_high{};
        float share = 0.0f;
    };
    /// Distance (metres) from a fire's box within which its sprite light replaces game lamps
    /// (RtTuning::SpriteLightReplace). Measured from the box because a tall fire's
    /// lamp sits at its foot, far from its centre.
    [[nodiscard]] static float SpriteReplaces() noexcept;
    /// Whether the sprite light of a fire with this box replaces `lamp`, `away` metres from
    /// the box. A lamp that sways is replaced only by a fire a hand can hold, from within
    /// HeldReplace.
    [[nodiscard]] static bool SpriteReplaces(const KnownLamp& lamp,
                                             const std::array<float, 3>& low,
                                             const std::array<float, 3>& high,
                                             float away) noexcept;
    /// The nearest settled game lamp the box is near enough to replace, or null. `away`
    /// receives the distance to the nearest settled lamp whether or not it is in range.
    KnownLamp* SpriteLightsLamp(const std::array<float, 3>& low, const std::array<float, 3>& high,
                                float* away);
    std::vector<MeshLamp> mesh_lamps;
    std::vector<MeshLamp> sprite_lamps; ///< rebuilt every record
    u64 mesh_signature = 0;
    u32 mesh_merge_lines = 0;    ///< "point lights" lines printed (capped)
    u32 held_lines = 0;          ///< "is held" lines printed (capped)
    size_t mesh_logged_copies = ~size_t(0), mesh_logged_lamps = ~size_t(0); ///< the last line's
    u32 mesh_left_to_game = 0;   ///< this frame's merged lamps left to a game lamp near them
    /// Merges the marked point lights into mesh_lamps (MeshLightMerge), leaving out those near
    /// a light of the map's files, and adds the placed lights as they are. Runs only when they
    /// or the light files changed.
    void MergePointLights(const std::vector<RtMeshMarks::PointLightAt>& lights);
    /// A lamp this far (metres) from where it was first seen is carried (KnownLamp::moving).
    /// World lamps are drawn at one position, but a walking torch bearer steps a few cm a
    /// frame, under the 30 cm that identifies a lamp, which would leave lit copies of the
    /// torch behind.
    static constexpr float MovedFromAnchor = 0.5f;
    /// A lamp this far from where it was first seen is held by something alive
    /// (KnownLamp::swayed): a standing torch bearer sways a quarter metre. A sprite light
    /// takes such a lamp's place only as its own flame: from within HeldReplace metres, and
    /// only a fire whose box is no longer than HeldFlame metres (a candle, a lantern). A pyre
    /// does not switch off the torch held next to it.
    static constexpr float SwayedFromAnchor = 0.05f, HeldReplace = 0.5f, HeldFlame = 1.5f;
    /// Carried lights (docs/RT_SHADOWS.md, "Torch carriers: carried lamps"). Between two of its
    /// draws a torch can travel more than the 30 cm that identifies a lamp, which would leave a
    /// lit copy behind. A light no known lamp claims within 30 cm therefore takes the nearest
    /// lamp of its colour seen in the last CarriedRecords records, within CarriedStep metres plus
    /// CarriedStepPerRecord per record since it was seen.
    static constexpr u64 CarriedRecords = 8;
    static constexpr float CarriedStep = 0.75f, CarriedStepPerRecord = 0.5f;
    /// The step for an effect's light (no placed light at its spot). A bullet's light flies
    /// 1-3 m a frame, so an effect lamp seen last record and not drawn now follows a new light
    /// of its tint this far (m).
    static constexpr float CarriedStepEffect = 3.5f;
    /// A moving lamp the game has not drawn for this many records is gone; it fades over the
    /// last CarriedFade of them.
    static constexpr u64 CarriedUnseen = 20, CarriedFade = 16;
    /// Effect lights (docs/RT_SHADOWS.md, "Effect lights"): lamps with no placed light at their
    /// spot (a gunshot's flash, sparks, a spell, a carried torch). One the game has not drawn
    /// for EffectUnseen records, with its light in view or with fewer than EffectSettled draws
    /// so far, is over and dropped at once. One record is enough because the game draws an
    /// effect's light every frame while it lasts. A lamp drawn fewer than EffectSettled
    /// records gives no bounce light either: the radiance cache averages 32 updates, so a
    /// flash's bounce would linger for seconds.
    static constexpr u64 EffectUnseen = 1, EffectSettled = 48;
    /// With the table full, a lamp the game drew this frame gives its slot only to a new lamp
    /// whose light reaches this many metres nearer the camera, so two lamps about as far away
    /// do not take turns as the camera moves.
    static constexpr float DrawnLampSlack = 10.0f;
    /// For the log: steps followed, the largest, those after a gap, moving lamps faded out,
    /// new lamps made near a recent one (not followed); lines printed.
    u32 carried_steps = 0, carried_gaps = 0, carried_faded = 0, carried_near_new = 0;
    float carried_largest = 0.0f;
    u32 carried_logged = 0;
    u32 lamps_evicted_logged = 0; ///< "table full" lines printed (first 100)
    u32 carried_trace_lines = 0; ///< `RT lamps: trace` lines printed (capped)
    u64 carried_next_report = 0;
    std::vector<KnownLamp> known_lamps;
    u64 known_generation = ~0ull;
    RtPlacedLights placed_lights;
    /// Lamps the game has not drawn (docs/RT_SHADOWS.md, "Lamps the game has not drawn"). A
    /// light of the game's own list that has stayed put for ListSettled reads shines from the
    /// list while the camera is within ListNear metres of its light's reach, and stops past
    /// ListFar. One the game does not draw for ListInView records with its light in view is
    /// not lit in the game: it goes dark and its object is not taken again (`list_refused`).
    /// A lamp whose object has been off the list for ListGone reads is gone.
    static constexpr u32 ListSettled = 30, ListInView = 30, ListGone = 30;
    static constexpr float ListNear = 60.0f, ListFar = 80.0f;
    RtGameLights game_lights;
    /// The loaded maps whose items the light list was given (RtGameLights::SetSpots).
    std::vector<std::string> item_maps;
    void PumpItemSpots();
    /// A light of the game's list shown at `brightness` (a steady edit's) times its pulse,
    /// whatever its power is now: its hue at that brightness, and a highlight of the object's
    /// highlight share of it.
    struct ListLit {
        std::array<float, 3> colour, specular;
    };
    [[nodiscard]] static ListLit ListSteady(const RtGameLights::Light& light, float brightness);
    std::vector<u64> list_refused;
    float list_specular_scale = 0.0f; ///< the last drawn lamp's highlight exponent scale
    /// For the log, since the last report: listed lamps made, drawn by the game later,
    /// refused, lamps whose light the game took away; and the drawn colour against the
    /// list's for lamps drawn now (least, most, sum, count), placed lights and others.
    u32 list_made = 0, list_drawn = 0, list_refusals = 0, list_gone = 0;
    struct ListRatio {
        float least = 1e9f, most = 0.0f, sum = 0.0f;
        u32 count = 0;
    };
    std::array<ListRatio, 2> list_colour{}, list_highlight{};
    /// The edits to the game's lamps made in the menu (docs/RT_SHADOWS.md, "Game lamp edits")
    /// and the menu's selected lamp. A lamp is picked by its marker (BbSettings rt_lamp_pick)
    /// and kept by position, so the selection outlives the lamp's slot in the table. An
    /// edit's values go to the shader in the lamp table write (GameLampRequests, LampEdit).
    RtLampMarks lamp_marks;
    /// The marked sprite textures. A mist mark's slot is its index; other sprite textures the
    /// particle draws name take the slots after MistSlots (sprite_slots). The smoke probe
    /// reports textures by slot.
    RtSpriteMarks sprite_marks;
    /// The game's wind, measured from the sprites it carries (WindSprite).
    RtGameWind game_wind;
    std::chrono::steady_clock::time_point game_wind_frame{}; ///< when its last frame ended
    /// Ends the wind's frame (the sprites of the frame just drawn) and publishes the
    /// measurement to the menu.
    void UpdateGameWind();
    /// How far the fog's noise has drifted (m). xyz: with the game's wind, level only (y
    /// stays 0, so the fog does not rise or sink with the sprites). w: along each noise
    /// layer's own heading with the Fog wind setting (rt_bounce.comp WindDrift). With curled
    /// wisps Fog wind goes into xyz along a fixed heading and w stays. Summed a frame at a
    /// time, because the game's wind turns and the share of each wind changes.
    std::array<float, 4> fog_drift{};
    /// The wind the fog drifts with now (m/s, level): the game's wind times `wind_follow`
    /// times its share (curled wisps: plus Fog wind's share).
    std::array<float, 2> fog_drift_wind{};
    float fog_drift_time = 0.0f; ///< the fog clock (s) at the last sum
    /// The game's wind has been measured with full trust in `fog_wind_area`. From then on the
    /// fog keeps to the wind as last measured there, even with no sprite in view.
    bool fog_wind_known = false;
    u32 fog_wind_area = 0;
    /// Adds the frame up to `time` (the fog clock, s) to fog_drift: the game's wind times
    /// `fog.wind_follow` by the share the measurement is trusted (in whole once it was
    /// measured in this area), and `fog.wind` by the rest.
    void AdvanceFogDrift(const Options::Fog& fog, float time);
    /// Texture slots for particle draws (ParticleLightMode), after the mist marks' slots.
    /// A texture keeps its slot across frames, because the probe's slot bits are read back a
    /// frame or two late. A slot unused for SpriteSlotIdle frames can be reassigned.
    std::vector<SpriteTexture> sprite_slots;
    std::vector<u32> sprite_slot_frames;
    static constexpr u32 SpriteSlotIdle = 600;
    struct LampSelection {
        bool valid = false;
        /// A short effect light (not of the map's files, drawn under EffectYoung records when
        /// picked): keyed by its shape (its look's hue, radius and family), not its position.
        bool effect = false;
        /// A carried light (a torch; KnownLamp::moving when picked). It has no position to key
        /// an edit by, so its edit applies to every lamp of its look (RtLampMarks Alike).
        bool carried = false;
        std::array<float, 3> position{};
        /// The lamp's look, the key of an effect's or an Alike edit made for it: as picked,
        /// except the brightness, which follows the lamp's peak while it is in the table.
        RtLampMarks::Look look;
        u32 id = 0;
        float radius = 0.0f, brightness = 0.0f; ///< the game's, last seen in the table
    };
    /// A light the game has drawn for fewer records than this, and that is not one of the
    /// map's placed lights, is an effect light for the edits. Picked, it is keyed by its
    /// shape, and only such lights take a shape edit (a candle lamp of the same hue and radius
    /// does not).
    static constexpr u64 EffectYoung = 120;
    LampSelection lamp_selection;
    int lamp_pick_serial = 0; ///< BbSettings rt_lamp_pick_serial last acted on
    /// The lamp life log (docs/RT_SHADOWS.md, "Floating lights") records each lamp's arrival,
    /// the game ceasing to draw it while its light is in view (LifeGap records in a row), its
    /// return and its drop, and every LifeReport records how the game draws the lamps in view
    /// by distance.
    static constexpr u64 LifeGap = 10, LifeReport = 600;
    static constexpr u32 LifeLines = 4000, LifeBuckets = 13; ///< 5 m each, the last 60 m+
    u32 life_lines = 0, next_lamp_id = 1;
    u64 next_life_report = 0;
    struct LifeBucket {
        u32 drawn = 0, not_drawn = 0; ///< lamp-records with the light in view
        double ratio = 0.0;           ///< sum over drawn placed lamps: drawn / placed colour
        u32 ratios = 0;
    };
    std::array<LifeBucket, LifeBuckets> life_placed{}, life_effect{};
    u32 life_new = 0, life_stops = 0, life_returns = 0, life_revived = 0, life_dropped = 0;
    /// Since the last life report: effect lights dropped (EffectUnseen), and lamps drawn again
    /// after a short gap, by the gap's length in frames.
    u32 life_effect_drops = 0;
    std::array<u32, LifeGap> life_gaps_placed{}, life_gaps_effect{};
    /// Since the last life report: drawn lamps left out of the trace (the table full of lamps
    /// nearer than them), the most drawn in a frame.
    u32 life_untraced = 0, life_most_drawn = 0;
    /// Since the last life report: kept lamps that gave their slot to a nearer new lamp, those
    /// of them the game drew that frame.
    u32 life_evicted = 0, life_evicted_drawn = 0;
    u32 drawn_lamps = 0; ///< this frame's distinct drawn lamps (within 30 cm: one), for the log
    /// The placed light at a lamp's position (cached per table version), else null.
    const RtPlacedLights::Light* PlacedLight(KnownLamp& lamp);
    /// Fill lights (docs/RT_SHADOWS.md, "Fill lights"): the lights the map's files place
    /// where no flame stands (RtPlacedLights::Classify), or as a lamp's edit says. With
    /// Options::remove_fill_lights they take no slot, except for the menu's lamp markers (a
    /// lamp is picked by its marker). FillLightAt: whether a game lamp at `at` with this look
    /// and k is one. FillLight: whether a known lamp is one (`edit`: its edit, LampEdit).
    [[nodiscard]] bool FillLightAt(const std::array<float, 3>& at, const RtLampMarks::Look& look,
                                   float k) const;
    [[nodiscard]] bool FillLight(KnownLamp& lamp, const RtLampMarks::Edit* edit);
    /// The placed lights' and the spots' versions the rule last ran for; a count that changes
    /// with its answers; the number of fill lights by the rule.
    u32 fill_placed_version = ~0u, fill_spots_version = ~0u, fill_version = 0, fill_by_rule = 0;
    bool fill_out = false; ///< this record: the fill lights take no slot
    /// Since the last life report: fill lights' draws left out (lamp-frames), fill lights
    /// taken out of the table.
    u32 fill_skipped = 0, fill_removed = 0;
    /// The k of a lamp without light in the frame's lamp table: a reach of a micrometre.
    static constexpr float DarkLampK = 1e12f;
    /// A lamp's look, the key of the edits kept by look: its flicker average's hue, the
    /// brightest it has been, the game's radius, its light shader family.
    static RtLampMarks::Look LampLook(const KnownLamp& lamp);
    /// The edit for a lamp, or null: its own by position (cached per table version), else the
    /// one for the lamps like it, else an effect light's by shape.
    const RtLampMarks::Edit* LampEdit(KnownLamp& lamp);
    /// Each record: the overlay's right-click on a lamp's marker selects it, the menu's
    /// sliders edit the selected lamp, and the selection's state goes to the menu.
    void GameLampRequests();
    /// Where to trace a lamp drawn at `drawn_at` (position, k); updates its game_ fields.
    static std::array<float, 4> LampPosition(KnownLamp& lamp, const std::array<float, 4>& drawn_at,
                                             bool drawn_last_frame);
    void TraceLampPositions(const std::array<float, 4>& camera) const;
    /// A lamp's placed light as text for the log: "placed light #N of <map> (radius, colour)"
    /// or "no placed light there (an effect's light)".
    std::string PlacedText(KnownLamp& lamp);
    u32 visible_lamps = 0; ///< this frame's, for the log
    std::unique_ptr<RtBuffer> lamp_glow; ///< 3 vec4 per lamp slot (rt_bounce.comp LampGlow)
    std::unique_ptr<RtBuffer> pre_effects; ///< vec4 per cell (CapturePreEffects)
    u64 pre_effects_frame = ~0ull;         ///< the frame it holds
    vk::UniqueDescriptorSetLayout pre_effects_layout;
    vk::UniquePipelineLayout pre_effects_pipeline_layout;
    vk::UniquePipeline pre_effects_pipeline;
    /// "The game's own fog": multiplies the fog amounts in the copy of the game's table by the
    /// scale, in place (rt_fog_scale.comp, ScaleGameFog).
    vk::UniqueDescriptorSetLayout fog_scale_layout;
    vk::UniquePipelineLayout fog_scale_pipeline_layout;
    vk::UniquePipeline fog_scale_pipeline;
    vk::UniqueDescriptorSetLayout particle_volume_layout; ///< smoke and mist's light volume
    vk::UniquePipelineLayout particle_volume_pipeline_layout;
    vk::UniquePipeline particle_volume_pipeline;
    /// The glow read back every ~600 captures for the log (`RT lamps: glow`).
    std::unique_ptr<RtBuffer> glow_readback;
    u64 glow_read_tick = 0, next_glow_read = 0;
    bool glow_read_pending = false;
    void ReportLampGlow();

public:
    /// Eye adaptation counters. vk_rasterizer increments eye_copy_draws; the `RT GI: eye:` log
    /// line prints and clears them all every 600 records.
    u64 eye_copy_draws = 0;    ///< scene-copy draws seen
    u64 eye_applies = 0;       ///< ApplyExposure calls (a draw followed the scene copy)
    u64 eye_capture_calls = 0; ///< CaptureScene calls
    u64 eye_capture_stale = 0; ///< of those, dropped because no Record had run that frame
    u64 eye_capture_no_depth = 0; ///< of those, dropped because there was no depth image
    u64 eye_captures = 0;      ///< captures that ran

    /// World position and falloff k (1 / radius^2) of each lamp known in this area, for logs
    /// elsewhere.
    [[nodiscard]] std::vector<std::array<float, 4>> KnownLampPositions() const {
        std::vector<std::array<float, 4>> out;
        for (const auto& lamp : known_lamps) {
            out.push_back(lamp.position_k);
        }
        return out;
    }

private:
    u32 light_draws = 0;       ///< hooked light draws this frame
    u32 dropped = 0;           ///< lights over MaxFrameLights this frame

    // Camera and size of the last recorded frame, for reprojection.
    bool camera_valid = false;
    std::array<float, 12> prev_view{};
    std::array<float, 4> prev_proj{};
    std::array<float, 2> prev_jitter{};
    u32 prev_width = 0, prev_height = 0;
    u32 frame_index = 0;

    // For CaptureScene: the camera of this frame's Record, then that of the captured picture.
    bool recorded = false; ///< Record ran this frame (its frame data is in frame_buffer)
    u32 recorded_frame = 0;
    std::array<float, 12> recorded_view{};
    std::array<float, 4> recorded_proj{};
    std::array<float, 2> recorded_jitter{};
    u32 recorded_width = 0, recorded_height = 0;
    bool scene_valid = false;
    bool scene_captured_this_frame = false;
    u32 scene_frame = 0;
    std::array<float, 12> scene_view{};
    std::array<float, 4> scene_proj{};
    std::array<float, 2> scene_jitter{};
    u32 scene_width = 0, scene_height = 0;
    bool scene_warned = false;
    std::array<u32, 8> stats_last{};
    u64 captures = 0;
    bool eye_warned = false;
    std::chrono::steady_clock::time_point automatic_exposure_time{};
    bool automatic_exposure_active = false;
    u32 eye_unmeasured = ~0u; ///< exposures applied since the last capture
    /// Glare levels (rt_exposure.comp): the picture at quarter size, then each level half the
    /// size of the one before.
    struct GlareLevel {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
        u32 width = 0, height = 0;
    };
    std::vector<GlareLevel> glare_levels;
    u32 glare_width = 0, glare_height = 0; ///< picture size the levels were made for
    bool glare_fresh = false;              ///< just created; image layouts not set yet
    vk::UniqueSampler glare_sampler;
    /// Creates glare_levels for a picture of this size, and again when the size changes.
    bool ReserveGlare(u32 width, u32 height);
    u64 next_stats = 0;
    // Radiance cache: the light settings it was filled with (a change empties it) and its log.
    bool cache_filled = false;
    u64 cache_generation = 0;
    u64 cache_mark_revision = 0;
    u32 cache_light_flags = 0;
    std::array<float, 18> cache_light_settings{}; ///< Record clears the cache when these change
    std::array<u32, 16> cache_stats_last{};
    u32 cache_stats_frame = 0;
    u32 cache_replaced_last = 0; ///< stats[76]: stale entries replaced
    /// stats[180-183] as last reported: the cache pass's updates, their bounce rays, their
    /// shadow rays and the lamps their lamp loops visited.
    std::array<u32, 4> cache_work_last{};
    u64 next_cache_stats = 0;
    /// The adaptive entry lifetime in frames (starts at CacheLifetime), and the controller's
    /// last reading of the live count (stats[8]) with the frame it was taken.
    float cache_lifetime = CacheLifetime;
    u32 cache_live_word = 0, cache_live_frame = 0;
    u64 next_sky_stats = 0;
    // Textures at ray hits: a 1x1 array bound while the albedo array is missing, the debug
    // view's pass and its log (stats 12-15 since the last report).
    vk::Image no_albedo_image{};
    VmaAllocation no_albedo_allocation{};
    vk::UniqueImageView no_albedo_view;
    vk::UniqueSampler no_albedo_sampler;
    bool no_albedo_ready = false;
    vk::UniqueDescriptorSetLayout learn_layout;
    vk::UniquePipelineLayout learn_pipeline_layout;
    vk::UniquePipeline learn_pipeline;
    /// Learned albedo per cache entry, plus one shared slot for the characters (rt_bounce.comp
    /// EntryAlbedo).
    std::unique_ptr<RtBuffer> entry_albedo;
    bool entry_albedo_cleared = false;
    u64 entry_albedo_generation = 0;
    u64 next_learned_report = 0;
    vk::UniqueDescriptorSetLayout albedo_debug_layout;
    vk::UniquePipelineLayout albedo_debug_pipeline_layout;
    vk::UniquePipeline albedo_debug_pipeline;
    std::array<u32, 4> albedo_stats_last{};
    std::array<u32, 8> character_stats_last{};
    u64 next_albedo_stats = 0;
    // RT reflections: passes, cells and history.
    vk::UniqueDescriptorSetLayout reflect_layout, reflect_final_layout;
    vk::UniquePipelineLayout reflect_pipeline_layout, reflect_final_pipeline_layout;
    vk::UniquePipeline reflect_pipeline, reflect_final_pipeline;
    vk::UniqueDescriptorSetLayout mirror_layout; ///< path-traced water reflections (MIRROR)
    vk::UniquePipelineLayout mirror_pipeline_layout;
    vk::UniquePipeline mirror_pipeline;
    vk::UniqueDescriptorSetLayout water_surface_layout; ///< the water surface (WATER_SURFACE)
    vk::UniquePipelineLayout water_surface_pipeline_layout;
    vk::UniquePipeline water_surface_pipeline;
    /// Volumetric fog (ApplyFog): the passes that light the froxels and apply them per pixel.
    /// Its buffers are declared further down: the froxels in two halves (last frame's history
    /// and this frame's), the per-pixel result for the water pass and the parameters.
    vk::UniqueDescriptorSetLayout fog_volume_layout, fog_integrate_layout, fog_apply_layout,
        fog_shape_layout, fog_tiles_layout, fog_shade_layout, fog_flow_layout, fog_air_layout,
        fog_beams_layout;
    vk::UniquePipelineLayout fog_volume_pipeline_layout, fog_integrate_pipeline_layout,
        fog_apply_pipeline_layout, fog_shape_pipeline_layout, fog_tiles_pipeline_layout,
        fog_shade_pipeline_layout, fog_flow_pipeline_layout, fog_air_pipeline_layout,
        fog_beams_pipeline_layout;
    vk::UniquePipeline fog_volume_pipeline, fog_integrate_pipeline, fog_apply_pipeline,
        fog_shape_pipeline, fog_tiles_pipeline, fog_shade_pipeline, fog_flow_pipeline,
        fog_air_pipeline, fog_beams_pipeline;
    /// Fog flow (FOG_FLOW; docs/RT_SHADOWS.md, "The fog reacts to movement"): the air in a
    /// grid of world cells around the camera (FogFlowCells cells of FogFlowCellSize m). Per
    /// cell, in two halves (last frame's and this frame's): the air's velocity, how far it
    /// has carried the fog and what fills the cell (world surfaces, moving bodies). Also per
    /// cell: the three parts of the pressure solve and the curl's strength. fog_flow_stir
    /// holds what moving bodies alone pushed aside on the ground, with the air's standing
    /// velocity (rt_bounce.comp flow_stir).
    std::unique_ptr<RtBuffer> fog_flow_velocity, fog_flow_moved, fog_flow_moved_b,
        fog_flow_solid, fog_flow_pressure, fog_flow_stir;
    /// Ground mist (rt_bounce.comp ground_mist): its columns in two halves, the half written
    /// last, that half's window (first column in world metres, x and z) and area, whether the
    /// mist ran last frame, and the frames it ran since the last log line.
    std::unique_ptr<RtBuffer> fog_ground_mist;
    u32 fog_mist_half = 0;
    std::array<s32, 2> fog_mist_first{};
    u32 fog_mist_area = 0;
    bool fog_mist_held = false;
    u32 fog_mist_frames = 0;
    float fog_mist_time = 0.0f; ///< the fog clock (s) at its last run
    u32 fog_flow_half = 0;                  ///< the half written last
    std::array<s32, 3> fog_flow_first{};    ///< the grid's first cell at its last run
    u32 fog_flow_frame = 0;                 ///< frame_index of its last run
    float fog_flow_time = 0.0f;             ///< the fog clock (s) at its last run
    bool fog_flow_ran = false;              ///< it has run (the three above hold)
    u32 fog_flow_runs = 0;                  ///< run count (the shader's turn counter)
    /// Flow log (stats StatsFlowMoving to StatsFlowFurthest over the frames of a `RT fog:`
    /// line): frames, cells filled by moving bodies, cells tested for world surfaces that held
    /// one, the fastest air (m/s) and the furthest the fog was carried (m).
    u32 fog_flow_frames = 0, fog_flow_samples = 0;
    u64 fog_flow_moving = 0, fog_flow_still = 0;
    /// StatsFlowMoving, StatsFlowStill as last read
    u32 fog_flow_moving_read = 0, fog_flow_still_read = 0;
    float fog_flow_fastest = 0.0f, fog_flow_furthest = 0.0f;
    float fog_flow_stirred = 0.0f; ///< StatsFlowStirred: furthest the ground mist was pushed (m)
    /// Fog self-shadowing (FOG_SHADE): fog density in a grid of world cells around the camera
    /// (FogShadeCells cells of FogShadeCellSize m, a float each), written every frame it is
    /// enabled. FOG_VOLUME marches it toward each light.
    std::unique_ptr<RtBuffer> fog_shade;
    /// Light reaching the air (FOG_AIR; docs/RT_SHADOWS.md, "The air's light"), gathered by
    /// rays over many frames in a grid of world cells around the camera. Per cell: the light
    /// and the pass's own state; fog_air_due lists the cells due a ray this frame, after the
    /// indirect dispatch's header. Also the grid's first cell at its last run, whether it has
    /// run and the fog clock (s) then. For the log: the rays' running counts (StatsFogAir) as
    /// last read, their sums and the frames since the last `RT fog:` line.
    std::unique_ptr<RtBuffer> fog_air, fog_air_state, fog_air_due;
    std::array<s32, 3> fog_air_first{};
    bool fog_air_ran = false;
    float fog_air_time = 0.0f;
    static constexpr u32 StatsFogAir = 235, FogAirWords = 7;
    std::array<u32, FogAirWords> fog_air_read{};
    std::array<u64, FogAirWords> fog_air_sums{};
    u32 fog_air_frames = 0;
    /// The window lights' beam maps (FOG_BEAMS; docs/RT_SHADOWS.md, "Beam maps"): per window
    /// light slot a square of columns across its box, seen along the beam. A column holds where
    /// it meets the window's glass and where the light beyond lands (m along the beam), or -1
    /// where no glass lets light through. Traced again every frame, before the froxels read it.
    std::unique_ptr<RtBuffer> fog_beam_map;
    /// FOG_SHAPE (mist in the sprites' shape, and relit smoke's fog): the particle resolve
    /// count at the last run of each, and the window at the last run. A channel's half holds
    /// last frame's data when exactly one resolve came between.
    u64 fog_shape_resolve = ~0ull, fog_relit_resolve = ~0ull;
    std::array<float, 3> fog_shape_window{};
    /// Ground mist hint levels (Options::Fog::level_density; RtMistLevels): heights learned
    /// from the hint sprites' positions (NoteHintSprites), and the map around the camera,
    /// stored after FogParams in fog_params.
    RtMistLevels mist_levels;
    std::array<int, 2> mist_levels_first{};
    std::vector<RtMistLevels::MapTile> mist_levels_map;
    bool mist_levels_uploaded = false;
    u64 mist_hint_sprites = 0; ///< hint sprites noted since the last log line
    /// The three StatsMistColumns words as last read: ground mist columns that have ground,
    /// that are fed and that hold mist (rt_bounce.comp MistMain).
    std::array<u32, 3> fog_mist_columns_read{};
    /// StatsMistHeld as last read: columns with mist that walls hold against the wind.
    u32 fog_mist_held_read = 0;
    float fog_flow_highest = 0.0f; ///< StatsFlowLifted: furthest the fog was carried up (m)
    /// FOG_SHAPE log (stats 147-149, 158-159, summed over a `RT fog:` line's 600 frames): frames,
    /// cells read, cells with fog, cells held unseen, full cells, the densest cell's opacity.
    u64 fog_shape_frames = 0, fog_shape_read = 0, fog_shape_present = 0, fog_shape_held = 0,
        fog_shape_full = 0;
    float fog_shape_peak = 0.0f;
    /// Window beams in the fog (stats 157, 160-163, summed over the same frames): froxels whose
    /// sun ray crossed one tinted pane or two or more, and the beam's hue times 1024 (rgb).
    u64 fog_beam_one = 0, fog_beam_more = 0;
    std::array<u64, 3> fog_beam_hue{};
    /// The fog probe (rt_bounce.comp StatsFogProbe): its words of the stats buffer, the
    /// froxels' counts first, then what the pixel got. The counts at the probed pixel run on:
    /// as last read, and summed over the frames since the last report.
    static constexpr u32 StatsFogProbe = 216, FogProbeCounts = 13, FogProbeWords = 19;
    std::array<u32, FogProbeCounts> fog_probe_read{};
    std::array<u64, FogProbeCounts> fog_probe_sums{};
    /// The ground mist on the probed pixel's ray (rt_bounce.comp StatsMistProbe), kept as the
    /// counts above are.
    static constexpr u32 StatsMistProbe = 242, MistProbeWords = 5;
    std::array<u32, MistProbeWords> mist_probe_read{};
    std::array<u64, MistProbeWords> mist_probe_sums{};
    std::array<s32, 2> fog_probe_pixel{-1, -1};
    u32 fog_probe_frames = 0;
    /// Counts the frame's fog at `pixel` (-1: none probed) and logs it every FogProbeFrames.
    void ReportFogProbe(const std::array<s32, 2>& pixel);
    std::array<std::unique_ptr<RtBuffer>, 2> fog_froxels;
    /// Froxels smoothed across the screen (binding 60, written by FOG_INTEGRATE). The next
    /// frame's relit smoke reads it by address (see Shader::ParticleLight's header).
    std::unique_ptr<RtBuffer> fog_light;
    /// Per froxel, the number of frames of samples it holds (a float; 0 behind the scene). Two
    /// halves like the froxels: binding 56 is last frame's, 57 this frame's.
    std::array<std::unique_ptr<RtBuffer>, 2> fog_ages;
    /// Per tile, a vec4: the depth of its deepest pixel and the fractions of sky and sun the
    /// far haze there sees (binding 58; its own history, updated in place).
    std::unique_ptr<RtBuffer> fog_tiles;
    std::unique_ptr<RtBuffer> fog_integrated, fog_params;
    std::array<u32, 3> fog_grid{}; ///< the froxel grid the buffers hold (tiles x, y, slices)
    u32 fog_half = 0;              ///< the half the last frame wrote
    bool fog_history_valid = false; ///< last frame's half holds this grid
    bool fog_pairing_logged = false;
    u32 fog_logged_pairs = 0, fog_logged_layers = 0;
    float fog_logged_pair_distance = 0.0f;
    bool fog_applied_frame = false; ///< ApplyFog ran this frame (at the scene copy, after the
                                    ///< sprites, so they read fog_ran_last_frame)
    bool fog_ran_last_frame = false; ///< hide_sprites hides the sprites only when set
    bool fog_logged = false;        ///< whether the picture fit, as last logged
    u32 fog_log_frames = 0;
    Options::Fog fog_options;       ///< Record's copy, for ApplyFog later in the frame
    /// Fog uses the frame's depth and lighting inputs. Traced water also needs reflection
    /// outputs. Keep image IDs because Record's temporary views expire with its tick.
    struct LateBindings {
        bool water_ready = false;
#ifdef BB_SHARC
        bool shared_cache = false; ///< Use the pipelines matching this frame's binding 16.
#endif
        std::array<float, 3> eye{}; ///< the camera (world space)
        std::array<float, 2> look{}; ///< view direction along x and z (RtMistLevels::Watch)
        std::array<s32, 2> probe{-1, -1}; ///< the probed pixel (-1: none)
        float look_up = 0.0f;        ///< its upward component (-1: straight down)
        std::vector<std::pair<u32, vk::DescriptorBufferInfo>> buffers;
        std::vector<std::pair<u32, vk::DescriptorImageInfo>> samplers;
        struct FrameImage {
            u32 binding;
            VideoCore::ImageId id;
            vk::Format format;
            vk::ImageAspectFlags aspect;
            bool storage;
        };
        std::vector<FrameImage> images;
        vk::AccelerationStructureKHR tlas;
        u32 reflect_bounces = 1;
    } late;
    /// A pass after Record built on `late` (ShadeWaterSurface, ApplyFog): its descriptor
    /// writes and the data they point at. BeginLatePass fills it with Record's kept bindings;
    /// the pass adds its own images and buffers, then binds them before dispatching.
    /// EndLatePass defers destroying views and descriptors. Must not be moved once begun: writes
    /// point into its vectors (reserved up front) and at `tlas_info`.
    struct LatePass {
        std::vector<vk::ImageView> views;
        std::vector<vk::DescriptorImageInfo> image_infos;
        std::vector<vk::DescriptorBufferInfo> buffer_infos;
        std::vector<vk::WriteDescriptorSet> writes;
        vk::WriteDescriptorSetAccelerationStructureKHR tlas_info{};
        vk::UniqueDescriptorPool descriptor_pool;
    };
    std::vector<vk::DescriptorPoolSize> water_surface_pool_sizes;
    std::vector<vk::DescriptorPoolSize> fog_pool_sizes;
    /// Binds Record's buffers, array samplers and frame images (binding 1 the depth, 7, 17-19,
    /// 23), the G-buffer albedo copy as binding 2 (when it exists) and the TLAS as binding 3.
    /// Reserves room for `extra_images` BindLateImage and `extra_buffers` BindLateBuffer calls.
    void BeginLatePass(LatePass& pass, size_t extra_images, size_t extra_buffers);
    /// Binds scene image `id` (RtSceneImages::Bind, done now) as `binding`, in eGeneral for
    /// the compute pass.
    void BindLateImage(LatePass& pass, u32 binding, VideoCore::ImageId id, vk::Format format,
                       vk::ImageAspectFlags aspect, bool storage);
    void BindLateBuffer(LatePass& pass, u32 binding, const vk::DescriptorBufferInfo& info);
    void BindLateDescriptors(LatePass& pass, vk::CommandBuffer cmdbuf,
                             vk::PipelineLayout pipeline_layout,
                             vk::DescriptorSetLayout set_layout,
                             std::span<const vk::DescriptorPoolSize> pool_sizes);
    void EndLatePass(LatePass& pass);
    /// The G-buffer albedo as Record saw it, copied for ShadeWaterSurface. The game reuses
    /// the albedo target's memory for later passes, so by the water draws it holds another
    /// buffer's contents.
    VideoCore::UniqueImage water_albedo;
    u32 water_albedo_width = 0, water_albedo_height = 0;
    vk::ImageLayout water_albedo_layout = vk::ImageLayout::eUndefined;
    /// The picture before (0) and after (1) the game's layer draws under the water
    /// (CopyWaterLayer), and the frame each was taken in.
    struct WaterLayerCopy {
        VideoCore::UniqueImage image;
        u32 width = 0, height = 0;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        u32 frame = ~0u;
    };
    std::array<WaterLayerCopy, 2> water_layer;
    bool CopyWaterPicture(VideoCore::ImageId picture, WaterLayerCopy& copy, bool after_layer);
    WaterLayerCopy water_shoreline;
    const WaterLayerCopy* water_shoreline_copy = nullptr;
    VideoCore::ImageId water_shoreline_target{};
    struct WaterColorBatch {
        VideoCore::ImageId target{};
        u32 frame = 0;
        s32 flags = 0;
        bool wrote = false;
    } water_color_batch;
    VideoCore::UniqueImage water_color;
    vk::UniqueImageView water_color_view;
    u32 water_color_width = 0, water_color_height = 0;
    vk::ImageLayout water_color_layout = vk::ImageLayout::eUndefined;
#ifndef BB_PT_PUBLIC
    bool water_color_logged = false;
    bool water_tint_fade_logged = false;
#endif
    bool ReserveWaterColor(u32 width, u32 height);
    bool water_surface_logged = false; ///< whether the picture fit, as last logged
    u64 water_surface_frames = 0;      ///< frames the water surface was shaded
    u32 water_unshaded_logs = 0;       ///< NoteWaterUnshaded's lines so far (capped)
    /// The game's fog table for the water pass (NoteFogTable): zero-filled at creation (no
    /// fog until the first combine), refreshed by a GPU copy at each combine bind; stale
    /// rows between binds keep the last area's fog.
    std::unique_ptr<RtBuffer> fog_table_gpu;
    /// Table layout: 6 vec4 rows per material class (row 1 the distance fog's colour and
    /// luminance blend, row 2 its amount / start / density, row 3 the height fog's amount /
    /// height / rate / offset, row 4 its colour and blend), for FogTableClasses classes.
    static constexpr size_t FogClassFloats = 24;
    static constexpr size_t FogTableClasses = 256;
    /// A host-visible copy of the table, since guest memory holds zeros (the GPU fills it).
    /// Refreshed at each bind once the previous copy has completed; `fog_table_cpu` keeps the
    /// completed values (copied out before the next copy is issued) for the fog probe.
    std::unique_ptr<RtBuffer> fog_table_readback;
    u64 fog_table_readback_tick = 0;
    std::vector<float> fog_table_cpu;
    /// "The game's own fog" (SetGameFogScale, Options::Fog::game): the game's table is copied
    /// whole into `fog_table_scaled` (grown to the binding's size), its distance and height fog
    /// amounts are scaled on the GPU (rt_fog_scale.comp), and the copy is bound to the combine
    /// in the table's place. Also whether the last bind scaled, and the scale last logged. The
    /// game's buffer is never written and nothing comes from the readback: the game binds two
    /// different tables at the same place, so a readback's amounts may be the other table's.
    float game_fog_scale = 1.0f;
    std::unique_ptr<RtBuffer> fog_table_scaled;
    u64 fog_table_scaled_bytes = 0;
    bool fog_scaled_last = false;
    float fog_logged_scale = 1.0f;
    /// `fog_table_scaled` holds the table the last combine was given (false: it got the
    /// game's own, which `fog_table_gpu` copies).
    bool fog_table_scaled_bound = false;
    /// Creates fog_table_gpu zero-filled (recorded on the current command buffer). False
    /// when the allocation fails.
    bool EnsureFogTable();
    /// The game's fog table as the last combine applied it, for the passes that fog their
    /// own pixels after it (the traced water surface). Needs EnsureFogTable.
    vk::Buffer CombineFogTable() const;
    /// At the combine's bind, after the copies: copies the game's table into fog_table_scaled
    /// and scales its fog amounts by game_fog_scale in a compute pass. Returns the copy to
    /// bind, or null at scale 1 (the game's table is bound).
    vk::Buffer ScaleGameFog(vk::Buffer buffer, u64 offset, u64 bytes);
    std::unique_ptr<RtBuffer> reflect_raw, reflect_scratch;
    /// REFLECT's hit distance per cell (a float; rt_bounce.comp ReflectHit), read by
    /// REFLECT_FINAL in the same frame.
    std::unique_ptr<RtBuffer> reflect_hit;
    /// SpecularHitDistance's image (rt_bounce.comp spec_hit_img), at the size of the last
    /// Record with reflections. REFLECT_FINAL writes it whole; ShadeWaterSurface rewrites the
    /// forward water's pixels.
    VideoCore::UniqueImage spec_hit;
    vk::UniqueImageView spec_hit_view;
    u32 spec_hit_width = 0, spec_hit_height = 0;
    bool spec_hit_written = false; ///< written by this frame's Record
    /// Creates spec_hit for this size, and again when the size changes. False on failure.
    bool ReserveSpecularHit(u32 width, u32 height);
    /// Per cell, whether REFLECT found a see-through pane in front (rt_bounce.comp PaneCells).
    std::unique_ptr<RtBuffer> pane_cells;
    /// The final pass's branch counters (rt_bounce.comp ReflectCounts), copied into the stats
    /// at ReflectCountBase each frame; their last values, sums and frames since the last report.
    std::unique_ptr<RtBuffer> reflect_counts;
    bool reflect_counts_cleared = false;
    static constexpr u32 ReflectCountBase = 114, ReflectCountWords = 14; ///< stats 114-127
    std::array<u32, ReflectCountWords> reflect_count_last{};
    std::array<u64, ReflectCountWords> reflect_count_sums{};
    u64 reflect_count_records = 0, reflect_count_frames = 0;
    void ReportReflectCounts(u32 frame_number);
    std::array<std::unique_ptr<RtBuffer>, 2> reflect_history;
    bool reflect_history_valid = false, reflect_warned = false, reflect_logged = false;
    std::array<std::unique_ptr<RtBuffer>, 2> reflect_final_history;
    vk::DeviceSize reflect_final_failed_bytes = 0;
    bool reflect_final_history_valid = false;
    bool mirror_logged = false; ///< the mirror picture fit at the last change (logged)
    u64 mirror_frames = 0;      ///< frames the game's mirror view was path traced
    std::array<u32, 3> mirror_stats_last{}; ///< MIRROR's counters (material 155-157) last read
    u64 next_mirror_stats = 0;
    /// BB_RT_MIRROR_DEBUG=1: the MIRROR pass writes magenta, to check its picture is the water's
    static bool MirrorDebug() {
        static const bool on = [] {
            const char* env = std::getenv("BB_RT_MIRROR_DEBUG");
            return env && std::atoi(env) != 0;
        }();
        return on;
    }
    u32 reflect_history_index = 0;
    std::array<u32, 8> reflect_stats_last{};
    u32 probe_spec_count = 0; ///< the specular probe's counter (stats[88]) last reported
    u32 probe_diffuse_count = 0; ///< the diffuse pair's counter (stats[170]) last reported
    /// The stats buffer's words (rt_bounce.comp `stats[]`; the GLSL declarations match).
    /// Fog flow and ground mist counters start at StatsFogFlow (rt_bounce.comp StatsFlow*,
    /// StatsMist*). The particle shaders' smoke probe owns 150-156, 171-179 and 184-191
    /// (ParticleLight's Probe*Word); no other counter may use those words.
    static constexpr u32 StatsWords = 247;
    static_assert(StatsFogProbe + FogProbeWords <= StatsWords);
    static_assert(StatsMistProbe + MistProbeWords <= StatsWords);
    static_assert(StatsFogAir + FogAirWords <= StatsWords);
    /// BB_RT_PATH_NOISE=1: TRACE PATH's noise counts (rt_bounce.comp StatsNoise), read every
    /// frame because they keep counting and would wrap, summed over 600 frames.
    static constexpr u32 StatsNoise = 202, NoiseWords = 10;
    std::array<u32, NoiseWords> noise_last{};
    std::array<u64, NoiseWords> noise_sums{};
    u64 noise_frames = 0;
    void ReportPathNoise();
    static constexpr u32 StatsFogFlow = 192;
    static constexpr u32 StatsFlowMoving = StatsFogFlow, StatsFlowStill = StatsFogFlow + 1,
                         StatsFlowFastest = StatsFogFlow + 2, StatsFlowFurthest = StatsFogFlow + 3,
                         StatsMistColumns = StatsFogFlow + 4, StatsMistDeepest = StatsFogFlow + 7,
                         StatsFlowLifted = StatsFogFlow + 8, StatsMistHeld = StatsFogFlow + 9;
    /// rt_bounce.comp StatsFlowStirred, placed after the noise counts.
    static constexpr u32 StatsFlowStirred = StatsNoise + NoiseWords;
    static_assert(StatsFlowStirred < StatsWords);
    // The GPU counts in the tail of the fog parameter buffer while the CPU reads the last batch.
    struct FogCounters {
        std::unique_ptr<RtBuffer> readback;
        std::array<u32, StatsWords> totals{};
        u64 tick = 0;
        u32 frames = 0, pending = 0;
        u32 area = 0;
        u32 physics_area = 0;
        bool slow = false;
        bool air = false, flow = false, mist = false;
    } fog_counters;
    u32 BeginFogCounters(vk::CommandBuffer cmd, const Options::Fog& fog, bool air, bool flow,
                         bool mist);
    void EndFogCounters(vk::CommandBuffer cmd);
    /// Close hit counters (rt_bounce.comp StatsCloseListed, StatsCloseInPlace, StatsCloseApart):
    /// paths listed for PATH_CLOSE, paths that found the list full, and paths whose two
    /// results differ under `path_close_check`. They keep counting; summed over 600 frames.
    static constexpr u32 StatsCloseListed = StatsFlowStirred + 1, CloseWords = 3;
    static_assert(StatsCloseListed + CloseWords <= StatsWords);
    std::array<u32, CloseWords> close_last{};
    std::array<u64, CloseWords> close_sums{};
    u64 close_frames = 0;
    void ReportCloseHits(u32 pixels);
    std::unique_ptr<RtBuffer> path_probe; ///< rt_bounce.comp PathProbe (binding 40)
    u32 path_probe_frame = 0;             ///< its frame word last reported
    std::array<u32, 20> path_probe_ends{}; ///< its indirect counters (words 64-83) last reported
    std::array<u32, 20> path_probe_sky{}; ///< its sky counters (words 228-247) last reported
    std::array<u32, 3> path_probe_first_contact{}; ///< its floor counters (words 417-419)
#ifndef BB_PT_PUBLIC
    std::array<u32, 4> path_probe_precise{}; ///< its precise origin counters (52-54, 57)
    u32 path_precise_origins_change = 0; ///< zero-based first frame with the current setting
#endif
    /// PathProbe's window light counters as last reported: per light, the rays that reached
    /// the box and those that came through, then the frame count.
    std::array<u32, 2 * MaxWindowLights + 1> path_probe_windows{};
    std::array<u32, 12> reflect_probe_last{}; ///< the reflection probe's counters (log)
    bool reflect_origins = false;
#ifndef BB_PT_PUBLIC
    bool selective_origins = false;
    // Reports crossing the switch cannot compare origins until older GPU work finishes.
    u64 reflect_origins_transition_tick = 0;
    u32 reflect_origins_probe_last = 0; ///< material word 3, exact matches at the probe
#endif
    std::array<u32, 20> reflect_filter_last{}; ///< its filter's counters (material[164-183])
    u32 glass_probe_last = 0; ///< the glass probe's counter (log)
    // The sky map (docs/RT_SHADOWS.md, "The reflected sky"): its pass, buffers (cleared on first
    // use) and the area it was made in (a new one starts it over).
    vk::UniqueDescriptorSetLayout sky_layout;
    vk::UniquePipelineLayout sky_pipeline_layout;
    vk::UniquePipeline sky_pipeline;
    std::unique_ptr<RtBuffer> sky_map;   ///< vec4[2 x 512]: directions seen, the map looked up
    std::unique_ptr<RtBuffer> sky_accum; ///< uvec4[512]: this frame's samples
    bool sky_cleared = false;
    bool gi_sky_map_used = false; ///< the last Record's GI took its sky from the map (GameSkyColour)
    /// NaN guards (docs/RT_SHADOWS.md, "NaN guards"): rt_bounce.comp's per-site counts of
    /// non-finite light replaced by 0 (stats[NanCounts...]), and the counts last logged.
    static constexpr u32 NanCounts = 135, NanSites = 12;
    std::array<u32, NanSites> nan_reported{};
    u64 next_nan_check = 0;
    int nan_lines = 0;
    void ReportNans();
    /// The sky map, read back about every 600 captures for the `RT sky:` log line (brightness
    /// by azimuth, to check that the moon's side is brighter).
    std::unique_ptr<RtBuffer> sky_readback;
    u64 sky_read_tick = 0, next_sky_read = 0;
    bool sky_read_pending = false;
    std::array<float, 3> recorded_sun{}; ///< toward the sun (or moon), from the last Record
    /// Lamp table slots holding long distance lights in the last Record (one bit per slot).
    /// The far haze glows only around these.
    u64 recorded_distant_slots = 0;
    void ReportSkyMap();
    u64 sky_generation = 0, recorded_generation = 0;
    float recorded_sky = 0.0f; ///< the uniform sky's luminance (log)
    u64 next_reflect_stats = 0;
    // RT reflections: the material measurement pass, its counters and log.
    vk::UniqueDescriptorSetLayout material_layout;
    vk::UniquePipelineLayout material_pipeline_layout;
    vk::UniquePipeline material_pipeline;
    std::unique_ptr<RtBuffer> material;
    std::array<u32, 128> material_last{};
    bool material_started = false, material_warned = false;
    u64 next_material = 0;
    // Path tracing (rt_bounce.comp PATH): its passes, full-resolution buffers and history.
    vk::UniqueDescriptorSetLayout path_layout, path_temporal_layout, path_filter_layout,
        path_final_layout;
    vk::UniquePipelineLayout path_pipeline_layout, path_temporal_pipeline_layout,
        path_filter_pipeline_layout, path_final_pipeline_layout;
    vk::UniquePipeline path_pipeline, path_temporal_pipeline, path_filter_pipeline,
        path_final_pipeline;
    /// BB_RT_TIMING: a trace pass that times its parts (rt_bounce.comp PATH_TIMING); the
    /// stats' timing words (96-113) as last read, and their sums since the last report.
    vk::UniquePipeline path_timing_pipeline;
    static constexpr u32 TimingWords = 18;
    std::array<u32, TimingWords> timing_last{};
    std::array<u64, TimingWords> timing_sums{};
    std::array<u32, 4> timing_part_last{}; ///< the indirect path's parts (stats 128-131)
    std::array<u64, 4> timing_part_sums{};
    u64 timing_records = 0;
    void ReportPathTiming();
    /// BB_RT_PATH_TEST: parts of TRACE PATH left out on every pixel (cost tests).
    u32 path_test = 0;
    bool path_reject_self_floor = false;
    u32 path_reject_self_floor_change = 0; ///< zero-based first frame with the current setting
    bool path_precise_origins = false;
    /// BB_RT_PATH_VARIANT=1/2: the trace pass with the bounce / the direct light compiled out.
    vk::UniquePipeline path_variant_pipeline;
    /// The "Path cost" view (Options::path_view PathViewCost): the trace pass showing its cost.
    static constexpr u32 PathViewCost = 5;
    vk::UniquePipeline path_cost_pipeline;
    /// The trace pass built with the pixel probe and the hang probe, for frames that use them.
    /// The default pass has neither (rt_bounce.comp NO_PROBES).
    vk::UniquePipeline path_probe_pipeline;
    /// BB_RT_PATH_SPAN=1 (docs/RT_SHADOWS.md, "The trace pass's timeline"): the trace pass
    /// noting when its subgroups start and end (rt_bounce.comp PATH_SPAN); its words on the
    /// device, their copy for the host, the words last read and the sums since the last report.
    vk::UniquePipeline path_span_pipeline;
    std::unique_ptr<RtBuffer> path_span, path_span_read;
    static constexpr u32 SpanWords = 200;
    std::array<u32, SpanWords> span_last{};
    std::array<u64, SpanWords> span_sums{};
    double span_end_sum = 0.0, span_start_sum = 0.0;
    u64 span_reads = 0, span_records = 0;
    void ReportPathSpan();
    /// Close hits listed (docs/RT_SHADOWS.md, "Close bounces"; rt_bounce.comp PATH_CLOSE): the
    /// pass over the paths TRACE PATH listed, and their list (rt_bounce.comp CloseQueue: the
    /// indirect dispatch's header, then a record per path).
    vk::UniquePipeline path_close_pipeline;
    std::unique_ptr<RtBuffer> path_close;
    static constexpr vk::DeviceSize CloseHeaderBytes = 32, CloseRecordBytes = 64;
    u32 path_close_capacity = 0; ///< paths the list holds
    /// BB_RT_CLOSE_QUEUE=2: listed paths also continue in place, and PATH_CLOSE compares the two.
    bool path_close_check = false;
    // A failed optional pipeline leaves Standard usable.
    struct SamplingPass {
        vk::UniquePipeline pipeline;
        bool failed{};
        vk::Pipeline Get(vk::Device device, vk::PipelineLayout layout, std::span<const u32> code);
    };
    SamplingPass rr_lobe_trace, rr_lobe_reflect, rr_lobe_composite;
    struct RaygenPipelines;
    struct MainPipelines;
    std::unique_ptr<MainPipelines> main_pipelines;
#ifndef BB_PT_PUBLIC
    int main_pipeline_used = 0;
    std::unique_ptr<RaygenPipelines> reflection_pipelines;
    int reflection_pipeline_used = 0;
    SamplingPass rr_lobe_fast_trace, expanded_probe_trace, later_probe_trace, shared_cell_reflect;
    SamplingPass leaf_fast_trace, direct_fast_trace, direct_leaf_fast_trace;
    SamplingPass direct_reflect, direct_composite, rough_reflect;
    SamplingPass lean_fog_volume;
#endif
    bool rr_lobe_fast_active = false;
    SamplingPass expanded_trace, expanded_fast_trace, expanded_reflect, expanded_composite;
    SamplingPass sharp_trace, sharp_fast_trace;
    struct ContinuationPasses {
        SamplingPass trace, fast, close;
    };
    ContinuationPasses later_passes;
    struct LobeSampling {
        bool later_lobes{}, prioritize_sharp{};
#ifndef BB_PT_PUBLIC
        bool roulette{}, share_cell_ray{}, leaf_direct{}, direct_materials{};
        bool direct_reflect{}, direct_sharp{}, rough_estimate{};
#endif
        bool operator==(const LobeSampling&) const = default;
    };
    LobeSampling lobe_sampling_recorded{}, lobe_sampling_active{};
    // Keep the frame request separate from the last submitted mode for history resets.
    bool rr_expanded_recorded = false;
    bool rr_expanded_active = false;
    bool rr_lobe_active = false;
    BbSettings::LightSampling sampling_used{};
    bool manual_static_foliage = false; ///< Last classification used for lighting history.
#ifndef BB_PT_PUBLIC

    // Keep the last applied gains so reuse never mixes two lighting comparisons.
    struct IndirectLighting {
        float strength = RtTuning::BounceStrength;
        float brightness = RtTuning::BounceAlbedoBoost;
        float colour = RtTuning::BounceColour;
        float sky = 1.0f, sun = 1.0f, lamps = 1.0f;
        bool operator==(const IndirectLighting&) const = default;
    } indirect_lighting;

    std::array<SamplingPass, 2> r2_trace, rr_adaptive_trace;
    SamplingPass rr_lobe_probe_trace;
    std::array<SamplingPass, 2> restir_trace;
    SamplingPass rr_history_pass;
    SamplingPass solid_moon_trace;
#ifdef BB_SHARC
    // Match the std430 header at binding 75 (diffuse) or 16 (shared). All arrays align to 16 bytes.
    struct SharcHeader {
        u64 keys, accumulation, resolved;
        u32 capacity, frame;
        std::array<float, 4> camera, previous;
    };
    static_assert(sizeof(SharcHeader) == 64 && offsetof(SharcHeader, camera) == 32);
    // Two 32-byte signals share one key per slot. The remaining space holds requests
    // from the previous frame. Neither layout can be read until its first clear.
    static constexpr u32 SharedSlots = 1u << 20;
    static constexpr u32 SharcRequests = 16384;
    static_assert(sizeof(SharcHeader) + 72ull * SharedSlots + 16 + 16ull * SharcRequests <=
                  40ull * CacheSlots);
    struct SharcPasses {
        SamplingPass update, resolve;
        std::array<SamplingPass, 2> query; ///< Plain and cursor-probe traces share the same grid.
    };
    struct {
        SharcPasses diffuse, all;
        // An unavailable early query leaves the corresponding shared trace in place.
        std::array<SamplingPass, 2> early_query;
        SamplingPass close, cell, composite, mirror, water, air;
        std::unique_ptr<RtBuffer> storage;
        std::array<float, 4> camera{};
        u32 frame{}, bounces{};
        bool active{}, shared{}, failed{}, shared_failed{};
        const char* problem{};
    } sharc;
    bool PrepareSharc(vk::CommandBuffer cmd, const FrameData& frame, bool clear, bool shared,
                      bool probing);
#endif
    struct CutoutState;
    std::unique_ptr<CutoutState> cutouts;
    bool PrepareCutouts(vk::CommandBuffer cmd, const Options& options,
                        const vk::DescriptorBufferInfo& alpha,
                        const vk::DescriptorImageInfo& textures);
    // Only compatible consecutive traces may reuse diffuse reservoirs.
    struct RestirHistory {
        u64 marks{}, generation{};
        u32 frame{}, bounces{}, flags{}, test{};
        float sky_gain{};
        bool raw{};
        bool operator==(const RestirHistory&) const = default;
    };
    RestirHistory restir_history;
    bool restir_history_valid = false;
    // Only consecutive raw frames may read the temporary directional history in path_filter.
    bool rr_history_valid = false;
    u32 rr_history_frame = 0;
    u64 rr_history_marks = 0, rr_history_generation = 0;
    bool rr_history_half = false;
#endif
#ifdef BB_NRD
    void RetireNrd();
    void RetireNrdReflections();
    bool PrepareNrdReflections(vk::CommandBuffer cmd, vk::Extent2D cells, vk::Pipeline& trace,
                               vk::Pipeline& final_pass);
    std::unique_ptr<RtNrdPass> nrd_pass;
    // Reflection cells are independent of diffuse checkerboarding and its history.
    std::unique_ptr<RtNrdPass> nrd_reflections;
    std::unique_ptr<RtBuffer> nrd_reflection_hits;
    u64 nrd_reflection_revision = 0;
    bool nrd_reflections_ran = false;
    std::unique_ptr<RtBuffer> nrd_guide;
    const char* nrd_problem = nullptr;
    u64 nrd_mark_revision = 0;
    bool nrd_ran = false;
    bool nrd_r2 = false;
    bool nrd_adaptive = false;
    float nrd_restir_gain = 0.0f;
    std::array<std::unique_ptr<RtBuffer>, 2> nrd_restir_history;
    vk::DeviceSize nrd_restir_bytes = 0, nrd_restir_failed_bytes = 0;
    bool ReserveNrdRestir(vk::DeviceSize bytes);
    bool nrd_narrow = false;
#endif
    std::unique_ptr<RtBuffer> path_raw;                    ///< uvec4 per pixel (PATH)
    std::unique_ptr<RtBuffer> path_spec_raw;               ///< uvec2 per pixel: raw specular
    // Built-in history and ReSTIR GI records both occupy three uvec4s. RR can
    // use the same buffers because it skips the built-in temporal pass.
    static constexpr vk::DeviceSize PathHistoryRecordBytes = 3 * 4 * sizeof(u32);
    std::array<std::unique_ptr<RtBuffer>, 2> path_history;
    std::array<std::unique_ptr<RtBuffer>, 2> path_filter;  ///< uvec4 per pixel, ping-pong
    u32 path_capacity = 0;                                 ///< pixels in each buffer
    u32 path_history_index = 0;
    bool path_history_valid = false, path_warned = false, path_spec_warned = false;
    std::array<u32, 3> path_camera_classes{}; ///< image width, height and active class count
    std::array<u32, 8> path_logged{}; ///< the settings last logged (`RT path:`)
    // The GI probe's log.
    std::array<u32, 64> probe_last{};
    // The hang probe's log (rays that gave up, stats[77]).
    u32 floods_logged = 0;
    bool path_owns_lighting = false; ///< PathOwnsLighting (the last Record)
    /// Why the last frame was not path traced (nullptr: it was), logged at each change.
    void NoteNotTraced(const char* reason);
    const char* not_traced_reason = nullptr;
    u32 not_traced_since = 0;
    u32 not_traced_logged = 0;
    bool owns_logged = false;
    // The fresh start after a load (docs/RT_SHADOWS.md, "Frozen bright light after a load").
    u64 frames_without_record = 0;      ///< frames since the last Record (a load screen grows it)
    u64 records_since_start = 1u << 20; ///< Records since the last fresh start (FlagCacheHold)
    bool pending_fresh_start = false;   ///< latched until a Record runs
    u32 reflect_trace_last = 0; ///< the sharp-ray trace probe's counter (material[148])
    std::unique_ptr<RtBuffer> hang_probe; ///< BB_RT_HANG_PROBE: 2^21 words (host)
    u64 floods_next = 0;
    bool probe_started = false;
    u64 next_probe = 0;

    bool warned = false;
    u64 records = 0, next_report = 0;
    u64 next_eye_report = 0; ///< the `RT GI: eye:` counters line, every 600 records
    u32 reported_count = ~0u;
    std::vector<Light> reported;
};

} // namespace Vulkan
