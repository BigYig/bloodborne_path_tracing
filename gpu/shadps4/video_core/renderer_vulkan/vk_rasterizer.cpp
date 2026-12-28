// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <mutex>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <xxhash.h>
#include <cmath>
#include <mutex>
#include <set>
#include "video_core/renderer_vulkan/ui_composition.h"
#include "bbport_toggles.h"
#include "bbport_mesh_highlight.h"
#include "bbport_pt_log.h"
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/rt_forward_pane.h"
#include "video_core/renderer_vulkan/rt_circular_particles.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/rt_tuning.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_checkpoints.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_sampler.h"
#include "bbport_threads.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {
// Shadow research capture (GPU thread only): constant buffers already dumped this frame.
std::vector<u64> shadow_research_seen;
} // namespace

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

// Normal clip-space draws use the otherwise unused window offsets for projection
// jitter. Clip-disabled draws retain their screen-to-clip conversion. Reusing the
// two floats keeps PushData within Vulkan's guaranteed 128-byte push-constant size.
static void SetProjectionJitter(Shader::PushData& push, const AmdGpu::Regs& regs,
                                const std::array<float, 2>& jitter) {
    if (regs.IsClipDisabled()) return;
    push.xoffset = std::isfinite(push.xscale) && push.xscale != 0.f
                       ? jitter[0] / push.xscale : 0.f;
    push.yoffset = std::isfinite(push.yscale) && push.yscale != 0.f
                       ? jitter[1] / push.yscale : 0.f;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      rt_sun_marks{rt_areas}, rt_sky_marks{rt_areas}, rt_area_fog{rt_areas},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    // Before the rasterizer is bound: Liverpool enqueues buffers only once it sees it.
    draw_prep = std::make_unique<DrawPreparation>(pipeline_cache);
    scene_targets = std::make_unique<SceneTargets>(instance, scheduler, runtime, texture_cache);
    // Object motion first: it fixes the buffer addresses the motion shader variants embed.
    object_motion = std::make_unique<ObjectMotion>(instance, scheduler);
    // bbport: the cached motion pipelines need the motion buffers' addresses (given when they
    // are made), so they are preloaded only now.
    pipeline_cache.WarmUpMotion();
    camera_motion = std::make_unique<CameraMotion>(instance, scheduler, texture_cache, runtime);
    camera_motion->SetObjectMotion(object_motion.get());
    // bbport: RT needs ray query (docs/RT_SHADOWS.md); the menu shows the reason when it is off.
    BbSettings::ConfigureRtSupport(instance.IsRayQuerySupported(),
                                   "GPU or driver lacks Vulkan ray query (VK_KHR_ray_query)");
    // Fixes buffer addresses embedded in shader variants, so it runs before any pipeline compiles.
    RtBreadcrumbs::Init(instance, scheduler);
    rt_cache = std::make_unique<RtGeometryCache>(instance, scheduler);
    rt_accel = std::make_unique<RtAccel>(instance, scheduler, *rt_cache);
    rt_cache->accel_status = [this](u32 entry) { return rt_accel->Status(entry); };
    if (rt_accel->Enabled()) {
        rt_debug =
            std::make_unique<RtDebugView>(instance, scheduler, texture_cache, runtime, *rt_cache);
        rt_alpha = std::make_unique<RtAlphaTextures>(instance, scheduler, texture_cache, runtime);
        rt_albedo_tex =
            std::make_unique<RtAlbedoTextures>(instance, scheduler, texture_cache, runtime, *memory);
        rt_bounce = std::make_unique<RtBounce>(instance, scheduler, texture_cache, runtime);
        rt_bounce->describe_entry = [this](u32 entry) { return rt_cache->Describe(entry); };
        rt_bounce->describe_point = [this](const std::array<float, 3>& point) {
            return rt_cache->DescribeAt(point);
        };
        rt_bounce->describe_ray = [this](const std::array<float, 3>& origin,
                                         const std::array<float, 3>& dir) {
            return rt_cache->DescribeRay(origin, dir);
        };
        rt_foliage =
            std::make_unique<RtFoliage>(instance, scheduler, texture_cache, runtime, *rt_cache);
        // Created before the mesh marks: it takes over the placed lights their file still holds.
        rt_area_lights = std::make_unique<RtAreaLights>(rt_areas, *rt_cache);
        rt_marks = std::make_unique<RtMeshMarks>(instance, scheduler, *rt_cache);
        rt_cache->leaf_verdict = [marks = rt_marks.get()](u64 shader, u64 pixel_shader,
                                                          u32 triangles, u32 vertices) {
            return marks->LeafVerdict(shader, pixel_shader, triangles, vertices);
        };
        rt_rr_guides = std::make_unique<RtRrGuides>(instance, scheduler, texture_cache, runtime);
        BbSettings::Get().rt_bounce_problem = rt_bounce->Problem();
        rt_baked = std::make_unique<RtBaked>(instance, scheduler, texture_cache, runtime);
    }
    upscaler = std::make_unique<TemporalUpscaler>(instance, scheduler, texture_cache, runtime,
                                                  *camera_motion, *scene_targets);
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    GpuProfiler::Init(instance, scheduler);
    indirect_guard = std::make_unique<IndirectGuard::Checker>(instance);
    if (DrawPipeWanted()) {
        constant_ring = std::make_unique<ConstantRing>(instance, scheduler);
        draw_pipe = std::make_unique<DrawPipe>(&RunDrawPacket, this);
    }
    // bbport: this thread joins the texture binding helper before it changes image state.
    runtime.SetImageAccessHook(&JoinBindHelper, this);
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
}

Rasterizer::~Rasterizer() = default;

inline const AmdGpu::Regs& Rasterizer::Regs() const {
    return stage_regs ? *stage_regs : liverpool->regs;
}

inline AmdGpu::CbDbExtent Rasterizer::CbExtent(u32 index) const {
    return stage_regs ? pipe_cb_extent[index] : liverpool->last_cb_extent[index];
}

inline const AmdGpu::ComputeProgram& Rasterizer::CsRegs() const {
    return stage_cs ? *stage_cs : liverpool->GetCsRegs();
}

s32 Rasterizer::CsQueue() const {
    return stage_cs ? stage_queue : liverpool->CurrentQueue();
}

inline AmdGpu::CbDbExtent Rasterizer::DbExtent() const {
    return stage_regs ? pipe_db_extent : liverpool->last_db_extent;
}

namespace {
/// magic_enum::enum_contains, from a table: it scans every enumerator (per texture per draw).
bool IsKnownFormat(AmdGpu::DataFormat data_fmt, AmdGpu::NumberFormat num_fmt) {
    static const auto tables = [] {
        std::pair<std::array<bool, 256>, std::array<bool, 256>> t{};
        for (const auto value : magic_enum::enum_values<AmdGpu::DataFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.first[static_cast<u32>(value)] = true;
            }
        }
        for (const auto value : magic_enum::enum_values<AmdGpu::NumberFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.second[static_cast<u32>(value)] = true;
            }
        }
        return t;
    }();
    const u32 d = static_cast<u32>(data_fmt), n = static_cast<u32>(num_fmt);
    return d < 256 && n < 256 && tables.first[d] && tables.second[n];
}

} // namespace

bool Rasterizer::FilterDraw() {
    const auto& regs = Regs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && last.generation == generation && last.key_size == key_size &&
        std::memcmp(last.key.data(), key.data(), key_size) == 0) {
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    const auto remember = [&](VideoCore::ImageId image_id) {
        last.key = key;
        last.key_size = key_size;
        last.generation = generation;
        last.image_id = image_id;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    auto& memo = target_memo[hash % target_memo.size()];
    if (memo.generation == generation && memo.key_size == key_size &&
        std::memcmp(memo.key.data(), key.data(), key_size) == 0 && memo_enabled) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id);
        return memo.image_id;
    }
    make_desc();
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.desc = desc;
        remember(image_id);
    } else {
        last.generation = ~0ULL;
    }
    return image_id;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = CbExtent(cb);
        const u32 tag = 1;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
            col_buf, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = DbExtent();
        auto& [image_id, desc] = db_desc;
        const u32 tag = 2;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[AmdGpu::NUM_COLOR_BUFFERS],
            [&] {
                std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            },
            tag, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.first = {};
    }
    // bbport: the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera).
    gbuffer_draw = camera_motion->Enabled() && std::popcount(key.mrt_mask) >= 5 && db_desc.first;
    rt_second_view_draw = false;
    if (gbuffer_draw) {
        // A second, smaller view drawn through the same passes before the main view (a water
        // surface's mirror view) is not the scene. Its camera, captures, lamps and light passes
        // stay out of RT until the main view's G-buffer starts. The main view is last frame's
        // largest.
        const auto& depth = texture_cache.GetImage(db_desc.first);
        const std::array<u32, 2> extent{depth.info.size.width, depth.info.size.height};
        if (rt_gb_diag[0]++ == 0 || u64(extent[0]) * extent[1] <
                                        u64(rt_gb_diag_extent[0]) * rt_gb_diag_extent[1]) {
            rt_gb_diag_extent[0] = extent[0], rt_gb_diag_extent[1] = extent[1];
        }
        if (u64(extent[0]) * extent[1] > u64(rt_gb_diag_extent[2]) * rt_gb_diag_extent[3]) {
            rt_gb_diag_extent[2] = extent[0], rt_gb_diag_extent[3] = extent[1];
        }
        if (u64(extent[0]) * extent[1] > u64(gbuffer_frame_extent[0]) * gbuffer_frame_extent[1]) {
            gbuffer_frame_extent = extent;
        }
        rt_second_view = extent[0] < gbuffer_main_extent[0] || extent[1] < gbuffer_main_extent[1];
        if (rt_second_view) {
            ++rt_gb_diag[1];
            gbuffer_draw = false;
            rt_second_view_draw = true; // its camera is the water's mirror (NoteMirrorCamera)
            rt_second_view_extent = extent;
            if ((rt_mirror_views.empty() || rt_mirror_views.back().picture) &&
                rt_mirror_views.size() < 8) {
                rt_mirror_views.emplace_back();
            }
            if (!rt_mirror_views.empty()) {
                ++rt_mirror_views.back().draws;
            }
            if (rt_second_view_logged.size() < 16 &&
                std::ranges::find(rt_second_view_logged, extent) == rt_second_view_logged.end()) {
                rt_second_view_logged.push_back(extent);
                std::printf("RT: a second view's G-buffer %ux%u (the scene %ux%u) left out of "
                            "RT\n",
                            extent[0], extent[1], gbuffer_main_extent[0], gbuffer_main_extent[1]);
            }
        }
    }
    if (gbuffer_draw) {
        camera_motion->OnGBufferPass(db_desc.first);
    }
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    if (cb_descs[0].first) {
        last_colour_target = cb_descs[0].first; // the RT debug view's frame (DrawRecord)
    }
    // bbport: scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen passes): transparents and
            // effects start. Blended layers writing depth (decals, wet/blood ground) are
            // surfaces and stay in the history.
            if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
                !regs.depth_control.depth_write_enable &&
                (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
                upscaler->OnBlendedSceneDraw();
            } else if (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) {
                // A full-screen pass over the scene (the fog composite): the transparents are in.
                upscaler->OnSceneComposite();
            }
        }
    }
}

// bbport research (docs/RT_SHADOWS.md, "RT lamp bounce"): BB_STENCIL_TRACE=1 logs each distinct
// stencil state once per shader pair. The game splits its light shader families by stencil,
// so this shows which G-buffer shaders each family lights.
static void StencilTrace(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_STENCIL_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled || !regs.depth_control.stencil_enable || !regs.depth_buffer.StencilValid()) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_set<u64> seen;
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const u32 vs_hash = u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    const u32 ps_hash = ps ? u32(ps->pgm_hash) : 0;
    const auto& f = regs.stencil_ref_front;
    const auto& sc = regs.stencil_control;
    const u32 ref = u32(f.stencil_test_val) | u32(f.stencil_mask) << 8 |
                    u32(f.stencil_write_mask) << 16 | u32(f.stencil_op_val) << 24;
    const u32 ops = u32(sc.stencil_fail_front) | u32(sc.stencil_zpass_front) << 4 |
                    u32(sc.stencil_zfail_front) << 8 |
                    u32(regs.depth_control.stencil_ref_func) << 12 |
                    u32(regs.depth_control.backface_enable) << 15 |
                    u32(regs.depth_shader_control.stencil_op_val_export_enable) << 16 |
                    u32(regs.depth_shader_control.stencil_test_val_export_enable) << 17 |
                    u32(regs.depth_render_control.stencil_clear_enable) << 18;
    const u64 key = XXH3_64bits_withSeed(&ref, sizeof(ref),
                                         u64(vs_hash) << 32 ^ ps_hash ^ u64(ops) << 7);
    std::scoped_lock lock{mutex};
    if (seen.size() >= 512 || !seen.insert(key).second) {
        return;
    }
    std::printf("Stencil: vs %08x ps %08x func %u test %02x mask %02x write %02x op %02x "
                "fail/zpass/zfail %u/%u/%u backface %u export op %u test %u clear %u\n",
                vs_hash, ps_hash, u32(regs.depth_control.stencil_ref_func), f.stencil_test_val,
                f.stencil_mask, f.stencil_write_mask, f.stencil_op_val,
                u32(sc.stencil_fail_front), u32(sc.stencil_zpass_front),
                u32(sc.stencil_zfail_front), u32(regs.depth_control.backface_enable),
                u32(regs.depth_shader_control.stencil_op_val_export_enable),
                u32(regs.depth_shader_control.stencil_test_val_export_enable),
                u32(regs.depth_render_control.stencil_clear_enable));
}

/// bbport: a sprite's brightness in 0-1 from its vertex colour (bytes blue, green, red,
/// alpha): the strongest colour channel times alpha. Sprite lights flicker with it.
static float SpriteGlow(const u8* bgra) {
    return float(std::max({bgra[0], bgra[1], bgra[2]})) * float(bgra[3]) * (1.0f / 65025.0f);
}

/// bbport: reads sprites for the sprite lights from a draw that is not in the point-list
/// layout. The one such layout known is quads with world-space corners: the first stream
/// holds three floats per corner, the second the corner's colour. Each quad is one sprite at
/// the centre of its corners. Any other draw is reported as unreadable, and its layout is
/// logged for the first few draws of a light source texture.
static void NoteLightSpritesOtherwise(const auto& regs, Core::MemoryManager* memory,
                                      RtBounce& rt_bounce, const RtBounce::SpriteTexture& texture,
                                      const auto& attributes, const auto& bindings,
                                      const auto& streams) {
    constexpr u32 MostSprites = 256;
    const u32 vertices = regs.num_indices, instances = regs.num_instances.NumInstances();
    const size_t count_streams = std::min({streams.size(), attributes.size(), bindings.size()});
    // Log the layout for light source textures only, a few draws each.
    static std::unordered_map<u64, u32> logged;
    static u32 lines = 0;
    bool log = false;
    if (rt_bounce.LightSprite(texture)) {
        u32& draws = logged[texture.key];
        log = draws < 3 && lines < 60;
        draws += log;
        lines += log;
    }
    if (log) {
        std::printf("RT sprite lights: a draw of texture %016llx laid out otherwise: primitive "
                    "%u, %u vertices, %u instances, %zu streams:",
                    static_cast<unsigned long long>(texture.key), u32(regs.primitive_type),
                    vertices, instances, count_streams);
        for (size_t i = 0; i < count_streams; ++i) {
            std::printf(" [%zu] format %u at %+lld stride %u %s;", i, u32(attributes[i].format),
                        static_cast<long long>(streams[i].base_address) -
                            static_cast<long long>(streams[0].base_address),
                        u32(streams[i].GetStride()),
                        bindings[i].inputRate == vk::VertexInputRate::eInstance ? "per instance"
                                                                               : "per vertex");
        }
        std::printf("\n");
        for (u32 record = 0; record < 2; ++record) {
            for (size_t i = 0; i < count_streams; ++i) {
                const VAddr at = streams[i].base_address + u64(record) * streams[i].GetStride();
                if (!memory->IsValidGpuMapping(at, 0) || memory->ClampRangeSize(at, 16) != 16) {
                    continue;
                }
                float values[4];
                u8 bytes[16];
                std::memcpy(values, reinterpret_cast<const void*>(at), 16);
                std::memcpy(bytes, reinterpret_cast<const void*>(at), 16);
                std::printf("RT sprite lights:   record %u stream %zu: floats %g %g %g %g; bytes",
                            record, i, values[0], values[1], values[2], values[3]);
                for (const u8 byte : bytes) {
                    std::printf(" %02x", byte);
                }
                std::printf("\n");
            }
        }
    }
    const auto unread = [&](const char* why) {
        if (log) {
            std::printf("RT sprite lights:   not read: %s\n", why);
        }
        rt_bounce.NoteLightSpritesUnread(texture);
    };
    std::array<RtGameWind::Vec3, MostSprites> positions;
    std::array<float, MostSprites> sizes;
    // Quads with world-space corners: a single quad, or a quad list.
    if (count_streams >= 1 && attributes[0].format == vk::Format::eR32G32B32Sfloat &&
        bindings[0].inputRate == vk::VertexInputRate::eVertex && instances <= 1 &&
        streams[0].GetStride() >= 12 && vertices >= 4 && vertices <= 4 * MostSprites &&
        (vertices == 4 ||
         (regs.primitive_type == AmdGpu::PrimitiveType::QuadList && vertices % 4 == 0))) {
        const u32 stride = u32(streams[0].GetStride());
        const VAddr base = streams[0].base_address;
        const u64 bytes = u64(vertices - 1) * stride + 12;
        if (!memory->IsValidGpuMapping(base, 0) || memory->ClampRangeSize(base, bytes) != bytes) {
            unread("its first stream is not mapped");
            return;
        }
        const u32 quads = vertices / 4;
        // Corner colours are in the second stream. The first corner's is used for the quad.
        const u8* colours = nullptr;
        if (count_streams >= 2 && attributes[1].format == vk::Format::eR8G8B8A8Unorm &&
            streams[1].GetStride() == stride &&
            memory->IsValidGpuMapping(streams[1].base_address, 0) &&
            memory->ClampRangeSize(streams[1].base_address, u64(vertices - 1) * stride + 4) ==
                u64(vertices - 1) * stride + 4) {
            colours = reinterpret_cast<const u8*>(streams[1].base_address);
        }
        std::array<float, MostSprites> glows;
        for (u32 q = 0; q < quads; ++q) {
            float corner[4][3];
            RtGameWind::Vec3 middle{};
            bool finite = true;
            for (u32 k = 0; k < 4; ++k) {
                std::memcpy(corner[k],
                            reinterpret_cast<const u8*>(base) + size_t(q * 4 + k) * stride, 12);
                for (size_t axis = 0; axis < 3; ++axis) {
                    finite &= std::isfinite(corner[k][axis]) && std::abs(corner[k][axis]) < 1e5f;
                    middle[axis] += 0.25f * corner[k][axis];
                }
            }
            // Size: the diagonal over the square root of 2.
            float longest = 0.0f;
            for (u32 a = 0; a < 4 && finite; ++a) {
                for (u32 b = a + 1; b < 4; ++b) {
                    longest = std::max(longest, std::hypot(corner[a][0] - corner[b][0],
                                                           corner[a][1] - corner[b][1],
                                                           corner[a][2] - corner[b][2]));
                }
            }
            const float size = longest * 0.70710678f;
            if (!finite || !(size > 1e-3f) || !(size < 100.0f)) {
                unread("its first stream does not read as a quad's corners in the world");
                return;
            }
            positions[q] = middle;
            sizes[q] = size;
            glows[q] = colours ? SpriteGlow(colours + size_t(q * 4) * stride) : 1.0f;
        }
        if (log) {
            std::printf("RT sprite lights:   read: %u quad%s with corners in the world, the "
                        "first at (%.2f %.2f %.2f), %.3f m\n",
                        quads, quads == 1 ? "" : "s", positions[0][0], positions[0][1],
                        positions[0][2], sizes[0]);
        }
        rt_bounce.NoteLightSprites(texture, std::span(positions.data(), quads),
                                   std::span(sizes.data(), quads),
                                   std::span(glows.data(), quads));
        return;
    }
    unread("not a quad with corners in the world");
}

/// bbport: passes a bullet's streak to RtBounce (NoteStreaks). The streak is a ribbon with the
/// streak texture: a triangle strip whose first stream holds world positions, two vertices per
/// point along it, oldest first. It grows from the muzzle by a point a frame, then its tail
/// follows the head and catches up once the bullet stops. The tail and head are the middles
/// of the first and last vertex pairs.
static void NoteStreakDraw(const GraphicsPipeline* pipeline, const auto& regs,
                           Core::MemoryManager* memory, RtBounce& rt_bounce, u64 texture) {
    constexpr u32 MostVertices = 64;
    const u32 vertices = regs.num_indices;
    if (texture != RtBounce::StreakTexture ||
        regs.primitive_type != AmdGpu::PrimitiveType::TriangleStrip || vertices < 4 ||
        vertices > MostVertices || vertices % 2 != 0 || regs.num_instances.NumInstances() > 1) {
        return;
    }
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> streams;
    pipeline->GetVertexInputs(attributes, bindings, divisors, streams,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    if (streams.empty() || attributes.empty() ||
        attributes[0].format != vk::Format::eR32G32B32Sfloat || streams[0].GetStride() < 12) {
        return;
    }
    const u32 stride = u32(streams[0].GetStride());
    const VAddr base = streams[0].base_address;
    const u64 bytes = u64(vertices - 1) * stride + 12;
    if (!memory->IsValidGpuMapping(base, 0) || memory->ClampRangeSize(base, bytes) != bytes) {
        return;
    }
    const auto vertex = [&](u32 v, float* out) {
        std::memcpy(out, reinterpret_cast<const u8*>(base) + size_t(v) * stride, 12);
        return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]) &&
               std::abs(out[0]) < 1e5f && std::abs(out[1]) < 1e5f && std::abs(out[2]) < 1e5f;
    };
    float corner[4][3];
    if (!vertex(0, corner[0]) || !vertex(1, corner[1]) || !vertex(vertices - 2, corner[2]) ||
        !vertex(vertices - 1, corner[3])) {
        return;
    }
    std::array<float, 3> tail, head;
    for (size_t axis = 0; axis < 3; ++axis) {
        tail[axis] = 0.5f * (corner[0][axis] + corner[1][axis]);
        head[axis] = 0.5f * (corner[2][axis] + corner[3][axis]);
    }
    // A thin ribbon: the two vertices of a pair are close together.
    const auto apart = [](const float* a, const float* b) {
        return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
    };
    if (apart(corner[0], corner[1]) > 0.3f || apart(corner[2], corner[3]) > 0.3f ||
        apart(tail.data(), head.data()) > 30.0f) {
        return;
    }
    rt_bounce.NoteStreak(tail, head);
}

/// bbport: passes a spark draw to RtBounce (NoteGunfire). The game's spark shader draws points
/// of 48 bytes each: the first stream is a spark's world position, the third (+20) its
/// velocity. A draw whose sparks all sit at one spot and do not move yet is a spawn. Otherwise
/// the middle and mean velocity of its first MostSparks sparks are noted.
static void NoteSparkDraw(const GraphicsPipeline* pipeline, const auto& regs,
                          Core::MemoryManager* memory, RtBounce& rt_bounce) {
    constexpr u32 Stride = 48, VelocityAt = 20, MostSparks = 16;
    const u32 count = std::min<u32>(regs.num_indices, MostSparks);
    if (count == 0) {
        return;
    }
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> streams;
    pipeline->GetVertexInputs(attributes, bindings, divisors, streams,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    if (streams.size() < 3 || attributes.size() < 3 ||
        attributes[0].format != vk::Format::eR32G32B32Sfloat ||
        attributes[2].format != vk::Format::eR32G32B32Sfloat ||
        streams[0].GetStride() != Stride ||
        streams[2].base_address != streams[0].base_address + VelocityAt) {
        return;
    }
    const VAddr base = streams[0].base_address;
    const u64 bytes = u64(count - 1) * Stride + VelocityAt + 12;
    if (!memory->IsValidGpuMapping(base, 0) || memory->ClampRangeSize(base, bytes) != bytes) {
        return;
    }
    std::array<float, 3> first{}, middle{}, velocity{};
    bool spawn = true;
    for (u32 i = 0; i < count; ++i) {
        float at[3], moving[3];
        const u8* record = reinterpret_cast<const u8*>(base) + size_t(i) * Stride;
        std::memcpy(at, record, 12);
        std::memcpy(moving, record + VelocityAt, 12);
        for (int c = 0; c < 3; ++c) {
            if (!std::isfinite(at[c]) || std::abs(at[c]) > 1e5f || !std::isfinite(moving[c])) {
                return;
            }
            if (i == 0) {
                first[c] = at[c];
            }
            spawn &= std::abs(at[c] - first[c]) < 1e-3f && std::abs(moving[c]) < 1e-5f;
            middle[c] += at[c] / float(count);
            velocity[c] += moving[c] / float(count);
        }
    }
    rt_bounce.NoteSparks(spawn ? first : middle, spawn ? std::array<float, 3>{} : velocity,
                         spawn);
}

/// bbport: passes a sprite draw's world positions to RtBounce. Every draw feeds the bursts
/// (RtSpriteBursts) with each sprite's size; `wind` also feeds the game's wind (RtGameWind)
/// and `hint` the heights mist belongs at (RtMistLevels). The game draws its particles as
/// point lists, one vertex per sprite, 96 bytes each in eight streams over one buffer. The
/// last three streams are the rows of the sprite's 3 x 4 world matrix: the position is their
/// fourth elements, the size its longest column. A draw in any other layout is counted
/// (NoteSpritesUnread) and not read here. A draw with more than MostSprites sprites feeds
/// only the bursts, with its first MostSprites: the wind pairs a draw's sprites with
/// themselves a frame ago and the hints count them, so both need whole draws.
static void NoteSpritePositions(const GraphicsPipeline* pipeline, const auto& regs,
                                Core::MemoryManager* memory, RtBounce& rt_bounce,
                                const RtBounce::SpriteTexture& texture, bool wind, bool hint) {
    constexpr u32 Streams = 8, Stride = 96, FirstRow = 5, MostSprites = 256;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> streams;
    pipeline->GetVertexInputs(attributes, bindings, divisors, streams,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    const u32 drawn = regs.num_indices;
    // A draw in another layout may still be readable for the sprite lights.
    const auto otherwise = [&] {
        rt_bounce.NoteSpritesUnread();
        if (rt_bounce.LightSpriteWanted(texture)) {
            NoteLightSpritesOtherwise(regs, memory, rt_bounce, texture, attributes, bindings,
                                      streams);
        }
    };
    if (streams.size() != Streams || drawn == 0) {
        otherwise();
        return;
    }
    const u32 count = std::min(drawn, MostSprites);
    std::array<const float*, 3> rows;
    for (u32 row = 0; row < 3; ++row) {
        const auto& stream = streams[FirstRow + row];
        const u64 bytes = u64(count - 1) * Stride + 16;
        if (stream.GetStride() != Stride ||
            attributes[FirstRow + row].format != vk::Format::eR32G32B32A32Sfloat ||
            !memory->IsValidGpuMapping(stream.base_address, 0) ||
            memory->ClampRangeSize(stream.base_address, bytes) != bytes) {
            otherwise();
            return;
        }
        rows[row] = reinterpret_cast<const float*>(stream.base_address);
    }
    std::array<RtGameWind::Vec3, MostSprites> positions;
    std::array<float, MostSprites> sizes;
    for (u32 i = 0; i < count; ++i) {
        const size_t first = size_t(i) * (Stride / sizeof(float));
        positions[i] = {rows[0][first + 3], rows[1][first + 3], rows[2][first + 3]};
        float longest = 0.0f;
        for (size_t column = 0; column < 3; ++column) {
            longest = std::max(longest, std::hypot(rows[0][first + column], rows[1][first + column],
                                                   rows[2][first + column]));
        }
        sizes[i] = longest;
    }
    const std::span sprites(positions.data(), count);
    if (drawn <= MostSprites) {
        if (wind) {
            rt_bounce.NoteWindSprites(sprites);
        }
        if (hint) {
            rt_bounce.NoteHintSprites(sprites);
        }
    }
    // Sprite colours (the second stream, at +12 of each sprite) for the sprite lights.
    std::array<float, MostSprites> glows;
    std::span<const float> glow_span;
    if (const auto& colour = streams[1];
        rt_bounce.LightSpriteWanted(texture) &&
        attributes[1].format == vk::Format::eR8G8B8A8Unorm && colour.GetStride() == Stride &&
        memory->IsValidGpuMapping(colour.base_address, 0) &&
        memory->ClampRangeSize(colour.base_address, u64(count - 1) * Stride + 4) ==
            u64(count - 1) * Stride + 4) {
        const u8* const colours = reinterpret_cast<const u8*>(colour.base_address);
        for (u32 i = 0; i < count; ++i) {
            glows[i] = SpriteGlow(colours + size_t(i) * Stride);
        }
        glow_span = std::span(glows.data(), count);
    }
    rt_bounce.NoteBurstSprites(texture, sprites, std::span(sizes.data(), count), glow_span);
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// bbport: two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch };
struct TaskPacket {
    PacketKind kind;
    u32 size;
    Rasterizer::OrderedTask task;
};
struct DrawPacket {
    PacketKind kind;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent;
    AmdGpu::CbDbExtent db_extent;
    u64 ring_end; ///< constant ring position after this packet's copies
    s32 queue;    ///< the queue being decoded
};
struct PacketStage {
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 pad;
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = std::getenv("BB_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    const char* env = std::getenv("BB_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Stage B spins while draws flow. Measured ahead with 16 threads (+19%) and with 4 cores /
    // 8 threads (taskset, Steam Deck-like: +18%).
    return BbThreads::Available() >= 8;
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !BbToggle::Disabled(BbToggle::DrawPipeline);
}

bool Rasterizer::OnStageA() const {
#ifdef _WIN32
    // bbport (Windows): libc++ compares std::thread::id through winpthreads' pthread_equal,
    // which asks the kernel (GetThreadId) for both threads: two system calls per check, many
    // per draw. The numeric thread id comes from the TEB.
    return static_cast<u32>(gettid()) == liverpool->GetGpuCommandProcessorThreadId();
#else
    return std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
#endif
}

namespace {
/// Stage A: cycles waited per drain site (BB_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats) {
        draw_pipe->Drain(reason);
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
    }
}

bool Rasterizer::IsGpuSideThread() const {
    return OnStageA() || DrawPipe::OnStageB();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size) {
    if (!draw_pipe || !size) {
        return;
    }
    // Draws write the same buffers over and over: an entry for the range only moves on.
    const u64 position = draw_pipe->Head();
    const VAddr end = address + size;
    for (auto& write : pending_writes) {
        if (address <= write.end && write.begin <= end) {
            write.begin = std::min(write.begin, address);
            write.end = std::max(write.end, end);
            write.position = position;
            pending_min = std::min(pending_min, address);
            pending_max = std::max(pending_max, end);
            return;
        }
    }
    pending_writes.push_back({address, end, position});
    pending_min = std::min(pending_min, address);
    pending_max = std::max(pending_max, end);
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (pending_writes.empty() || address >= pending_max || address + size <= pending_min) {
        return false;
    }
    // Now and then drop entries whose writes the recording thread has done: the bounds shrink.
    if ((++pending_checks & 63) == 0) {
        std::erase_if(pending_writes, [&](const PendingWrite& write) {
            return draw_pipe->Reached(write.position);
        });
        pending_min = ~VAddr{0};
        pending_max = 0;
        for (const auto& write : pending_writes) {
            pending_min = std::min(pending_min, write.begin);
            pending_max = std::max(pending_max, write.end);
        }
    }
    const VAddr end = address + size;
    for (const auto& write : pending_writes) {
        if (address < write.end && write.begin < end && !draw_pipe->Reached(write.position)) {
            return true;
        }
    }
    return false;
}

RtBounce::SpriteTexture Rasterizer::SpriteTextureOf(const GraphicsPipeline* pipeline,
                                                    const PreparedDraw* prepared, bool overlay) {
    const auto& stage = pipeline->GetStage(Shader::SwStage::Fragment);
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage && candidate.num_images == stage.images.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    // The sprite is the first sampled image of sprite size. The scene's depth and colour, which
    // soft particles also read, are screen-sized.
    constexpr u32 SpriteSizeMax = 1024;
    constexpr u32 FingerprintBytes = 64 * 1024;
    constexpr u32 RefreshFrames = 300;
    for (u32 i = 0; i < stage.images.size(); ++i) {
        const auto& image = stage.images[i];
        if (image.is_written) {
            continue;
        }
        const AmdGpu::Image tsharp =
            prepared_stage ? prepared_stage->image_sharps[i] : image.GetSharp(stage);
        const VAddr address = tsharp.Address();
        const u32 width = u32(tsharp.width) + 1, height = u32(tsharp.height) + 1;
        if (address == 0 || tsharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid ||
            (!overlay && (width > SpriteSizeMax || height > SpriteSizeMax))) {
            continue;
        }
        const u32 format = u32(tsharp.GetDataFmt());
        auto& fingerprint = sprite_fingerprints[address];
        const u32 frame = rt_bounce->FrameIndex();
        if (fingerprint.texture.key == 0 || fingerprint.format != format ||
            fingerprint.texture.width != width || fingerprint.texture.height != height ||
            frame - fingerprint.frame > RefreshFrames) {
            if (!memory->IsValidGpuMapping(address, 0)) {
                continue;
            }
            // The fingerprint is a hash of the texture's top mip level, up to 64 KB. The old key
            // hashes a fixed 64 KB, which includes memory after a small texture and so can
            // change between sessions.
            const AmdGpu::DataFormat data_format = tsharp.GetDataFmt();
            const u64 block_bits = AmdGpu::NumBitsPerBlock(data_format);
            const u64 own = AmdGpu::IsBlockCoded(data_format)
                                ? u64((width + 3) / 4) * ((height + 3) / 4) * block_bits / 8
                                : u64(width) * height * block_bits / 8;
            const u64 bytes = memory->ClampRangeSize(address, FingerprintBytes);
            const auto key_of = [&](u64 hash) {
                // Never 0, which means none: size and format are folded in and the top bit set.
                return (hash ^ u64(width) << 48 ^ u64(height) << 32 ^ u64(format) << 24) |
                       1ull << 63;
            };
            const u64 old_key = key_of(XXH3_64bits(std::bit_cast<const u8*>(address), bytes));
            // For a texture of 64 KB or more, or of unknown size, both hashes are the same.
            const u64 key = own >= 16 && own < bytes
                                ? key_of(XXH3_64bits(std::bit_cast<const u8*>(address), own))
                                : old_key;
            // Move marks made under the old key to the new one.
            if (!overlay && key != old_key) {
                rt_bounce->AdoptSpriteKey(old_key, key);
                // Log when the old key changes while the new one holds.
                static u32 lines = 0;
                if (fingerprint.texture.key == key && fingerprint.old_key != 0 &&
                    fingerprint.old_key != old_key && lines < 40) {
                    ++lines;
                    std::printf("RT sprites: the texture at %llx (%u x %u, %llu bytes of its "
                                "own): its image's fingerprint %016llx holds while the 64 KB "
                                "from its address changed (%016llx -> %016llx): what lies "
                                "after it in memory changed\n",
                                static_cast<unsigned long long>(address), width, height,
                                static_cast<unsigned long long>(own),
                                static_cast<unsigned long long>(key),
                                static_cast<unsigned long long>(fingerprint.old_key),
                                static_cast<unsigned long long>(old_key));
                }
            }
            fingerprint.old_key = old_key;
            fingerprint.texture.key = key;
            fingerprint.texture.width = width;
            fingerprint.texture.height = height;
            fingerprint.format = format;
            fingerprint.frame = frame;
        }
        if (overlay) {
            // Sprite fingerprints always have their high bit set. Keep an overlay's visibility
            // separate even if the game reuses that image for an ordinary particle.
            return {fingerprint.texture.key & ~(1ull << 63), width, height, true};
        }
        return fingerprint.texture;
    }
    return {};
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out) {
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size) {
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return;
        }
        u8* dst = constant_ring->Data(*offset);
        if (source) {
            std::memcpy(dst, source, size);
        } else {
            memory->CopySparseMemory(address, dst, size);
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address});
    };
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !stage.flattened_ud_buf.empty()) {
                copy(index, stage.flattened_ud_buf.data(), 0,
                     stage.flattened_ud_buf.size() * sizeof(u32));
            }
            continue;
        }
        const auto vsharp = prepared_stage ? prepared_stage->buffer_sharps[index]
                                           : desc.GetSharp(stage);
        const VAddr address = vsharp.base_address;
        if (address == 0 || vsharp.GetSize() == 0) {
            continue;
        }
        const u64 size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (desc.is_written) {
            NotePendingGpuWrite(address, size);
            continue;
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread).
        if (size == 0 || size > VideoCore::BufferCache::STREAM_THRESHOLD ||
            buffer_cache.IsRegionGpuModified(address, size) || PendingWriteOverlaps(address, size)) {
            continue;
        }
        copy(index, nullptr, address, size);
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const AmdGpu::ComputeProgram* cs,
                          const IndirectDraw* indirect) {
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register copy starts as this one.
        pipe_regs = liverpool->regs;
        dirty.Clear();
        pipe_synced = true;
    }
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
#ifdef __GLIBCXX__
    for (size_t block = dirty.blocks._Find_first(); block < dirty.blocks.size();
         block = dirty.blocks._Find_next(block)) {
        blocks[num_blocks++] = static_cast<u16>(block);
    }
#else
    if (dirty.blocks.any()) {
        for (size_t block = 0; block < dirty.blocks.size(); ++block) {
            if (dirty.blocks.test(block)) {
                blocks[num_blocks++] = static_cast<u16>(block);
            }
        }
    }
#endif
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    // Constants: copied here into the ring, the recording thread only binds them.
    thread_local std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                            Shader::MaxStageTypes>
        rings;
    u32 num_stages = 0;
    u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
               num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            ring.clear();
            if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                CollectRingBindings(*stage, used_prepared, ring);
            }
            ++num_stages;
            size += sizeof(PacketStage) +
                    AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                                sizeof(u32)) +
                    u32(ring.size() * sizeof(RingBinding));
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
    }
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    if (verify) {
        size += sizeof(AmdGpu::Regs);
    }

    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify;
    packet.cb_extent = liverpool->last_cb_extent;
    packet.db_extent = liverpool->last_db_extent;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    packet.queue = liverpool->CurrentQueue();
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    for (u32 i = 0; i < num_blocks; ++i) {
        std::memcpy(out,
                    liverpool->regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto& ring = rings[stage_index++];
        auto& header = *reinterpret_cast<PacketStage*>(out);
        header = {stage,
                  stage->pgm_base,
                  static_cast<u32>(stage->user_data.size()),
                  static_cast<u32>(stage->flattened_ud_buf.size()),
                  static_cast<u32>(ring.size()),
                  0};
        out += sizeof(PacketStage);
        std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
        out += ring.size() * sizeof(RingBinding);
        std::memcpy(out, stage->user_data.data(), stage->user_data.size_bytes());
        std::memcpy(out + stage->user_data.size_bytes(), stage->flattened_ud_buf.data(),
                    stage->flattened_ud_buf.size() * sizeof(u32));
        out += AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                           sizeof(u32));
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(AmdGpu::ComputeProgram));
        out += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(AmdGpu::Regs));
        out += sizeof(AmdGpu::Regs);
    }
    dirty.Clear();
    draw_pipe->Commit(static_cast<u32>(out - start));
    PrintPipeStats();
}

void Rasterizer::RetireSubmission() {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle) {
    if (!UseDrawPipe() || BbToggle::Disabled(toggle)) {
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, size, task};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    draw_pipe->Commit(total);
    return true;
}

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    auto& self = *static_cast<Rasterizer*>(context);
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        task.task(self, data + sizeof(TaskPacket));
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    const u8* in = data + sizeof(DrawPacket);
    const auto* blocks = reinterpret_cast<const u16*>(in);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    auto& regs = self.pipe_regs;
    if (packet.regs_reset) {
        regs.SetDefaults();
    }
    for (u32 i = 0; i < packet.num_blocks; ++i) {
        std::memcpy(regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords, in,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        in += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        self.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const auto* words = reinterpret_cast<const u32*>(in);
        Shader::Info::ud_snapshots[i] = {stage.info, words, stage.ud_size, words + stage.ud_size,
                                         stage.flat_size, stage.pgm_base};
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
    }
    Shader::Info::num_ud_snapshots = packet.num_stages;
    self.num_ring_stages = packet.num_stages;
    const AmdGpu::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const AmdGpu::ComputeProgram*>(in);
        in += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::ud_snapshots[i];
            const auto& srt = snapshot.info->srt_info;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if (!srt.walker_func || snapshot.flat_size == 0 || snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            // Pointers in the tables may be stale by now: a fault only skips the check.
            sigjmp_buf recover;
            if (sigsetjmp(recover, 0)) {
                runtime_fault_recover = nullptr;
                continue;
            }
            runtime_fault_recover = &recover;
            srt.walker_func(snapshot.user_data, flat.data());
            runtime_fault_recover = nullptr;
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const AmdGpu::Regs*>(in);
        in += sizeof(AmdGpu::Regs);
        static u32 reports = 0;
        for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * AmdGpu::RegDirty::BlockWords;
            if (std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32)) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    stage_regs = &regs;
    self.pipe_cb_extent = packet.cb_extent;
    self.pipe_db_extent = packet.db_extent;
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        self.FilterDraw();
    } else if (cs) {
        stage_cs = cs;
        stage_queue = packet.queue;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                        packet.is_indexed, packet.index_offset);
    }
    Shader::Info::num_ud_snapshots = 0;
    self.num_ring_stages = 0;
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
}

void Rasterizer::PrintPipeStats() {
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0;
    static u64 last_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = __rdtsc();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited, stage A waited "
                "%.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            magic_enum::enum_name(AmdGpu::PM4ItOpcode(r)).data(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n");
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_busy = busy;
}

bool Rasterizer::FilterDrawPasses() const {
    // FilterDraw's checks without its side effects: false when it would skip the draw or run
    // a pass of its own (fast clear elimination, resolve, depth/stencil copy).
    const auto& regs = Regs();
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const PreparedDraw* prepared) {
    RENDERER_TRACE;
    MaybeSubmitEarly();
    BbStats::draws.fetch_add(1, std::memory_order_relaxed);

    // bbport: with the draw pipeline this thread only selects the pipeline and hands the draw
    // to the recording thread (DrawRecord there); draws FilterDraw handles itself run here.
    const bool pipelined = UseDrawPipe();
    if (pipelined && !FilterDrawPasses() &&
        !BbToggle::Disabled(BbToggle::PipelinedMemoryWrites)) {
        PostDraw(nullptr, nullptr, false, 0);
        return;
    }
    if (!pipelined || !FilterDrawPasses()) {
        DrainDrawPipe(DrawPipe::ReasonDraw);
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline({}, prepared);
    const PreparedDraw* used_prepared = pipeline_cache.UsedPrepared();
    if (prepared) {
        draw_prep->Count(pipeline != nullptr &&
                         prepared->state.load(std::memory_order_acquire) == PreparedDraw::Ready &&
                         prepared->reg_checksum == liverpool->gfx_reg_checksum);
    }
    if (!pipeline) {
        return;
    }
    if (pipelined && FilterDrawPasses()) {
        PostDraw(pipeline, used_prepared, is_indexed, index_offset);
        return;
    }
    DrawRecord(pipeline, used_prepared, is_indexed, index_offset);
}

// A mesh's signature for see-through glass: its vertex shader, index list and index count,
// shared by all its placements. Must match the signature in RtAccel::SetMarkedGlass.
static u64 RtGlassMesh(u64 shader, u64 indices, u32 index_count) {
    return shader ^ (indices * 0x9e3779b97f4a7c15ull) ^ (u64(index_count) << 1);
}

void Rasterizer::UpdateMarkedGlass() {
    const auto& settings = BbSettings::Get();
    // A Glass mark applies to all placements of a mesh except forward panes, which have
    // their own placement marks. Tinted panes keep their original game draw.
    rt_marked_glass.clear();
    const auto marks = rt_marks ? std::span<const u32>{rt_marks->EntryMarks()}
                                : std::span<const u32>{};
    for (u32 e = 0; e < marks.size(); ++e) {
        if ((marks[e] & RtMeshMarks::Glass) != 0) {
            rt_marked_glass.push_back(e);
        }
    }
    const bool glass_changed =
        rt_accel->SetMarkedGlass(rt_cache->Generation(), rt_marked_glass, marks);
    // See-through glass: from the next frame the glass's G-buffer draws are left out.
    const bool see_through = settings.rt_glass_see_through &&
                             settings.rt_glass_through && settings.rt_reflect;
    if (glass_changed || see_through != rt_see_through) {
        rt_see_through = see_through;
        rt_hidden_generation = rt_cache->Generation();
        rt_hidden_entries =
            see_through ? rt_accel->MarkedGlassEntries() : std::vector<u8>{};
        rt_hidden_meshes.clear();
        const auto entries = rt_cache->Entries();
        for (size_t i = 0; i < rt_hidden_entries.size() && i < entries.size(); ++i) {
            // Only the pane's exact forward draw can use its glass mark.
            if (rt_hidden_entries[i] && !entries[i].ForwardPane()) {
                const auto& key = entries[i].key;
                rt_hidden_meshes.insert(RtGlassMesh(key.shader, key.indices,
                                                    key.index_count));
            }
        }
    }
}

void Rasterizer::DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset) {
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    const auto& regs = Regs();
    // bbport: the pass copying a finished frame to a display buffer; the previous draw's
    // target is that frame.
    if (camera_motion->Enabled() && regs.color_buffers[0] &&
        FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address())) {
        {
            const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
            char info[192];
            std::snprintf(info, sizeof(info),
                          "the last frame start: ps %08x vs %08x to %llx, %d targets, after %u "
                          "draws (%u 5-target)",
                          ps ? u32(ps->pgm_hash) : 0u,
                          u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash),
                          (unsigned long long)regs.color_buffers[0].Address(),
                          std::popcount(pipeline->GetGraphicsKey().mrt_mask), rt_draws_since_start,
                          rt_gb_diag[0]);
            rt_frame_start_info = info;
            rt_draws_since_start = 0;
        }
        scene_started = false;
        if (rt_debug && BbSettings::Get().debug_view == BbSettings::DebugRtDepth) {
            if (const auto rt = rt_accel->Current(); rt.valid) {
                // The finished frame is the last colour target drawn. The draw just before the
                // display copy can have none.
                rt_debug->Record(cb_descs[0].first ? cb_descs[0].first : last_colour_target,
                                 camera_motion->Depth(),
                                 camera_motion->CurrentView(), camera_motion->RenderSize(),
                                 rt.tlas,
                                 {BbSettings::Get().probe_u, BbSettings::Get().probe_v});
            } else {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::printf("RT debug: view skipped: no TLAS this frame (%u instances)\n",
                                rt.instances);
                }
            }
        }
        // Fallback capture: the scene copy drew this frame but no capture fired. With a still
        // camera the cached descriptor-set fast path skips the BindTextures loop that sets
        // rt_scene_source, and the post chain may leave no draw after the copy. Eye adaptation
        // and the light from the picture need the picture every frame, so it is taken here
        // from the last known source. This must precede OnDisplayPass, while the frame's depth
        // is still valid.
        if (rt_bounce && !rt_picture_captured &&
            (rt_scene_source || (rt_scene_copy_seen && rt_scene_source_last))) {
            const auto& s = BbSettings::Get();
            const bool eye_on = s.rt_gi_eye && s.rt_path;
            if (s.rt_path && (RtTuning::LightFromPicture || eye_on || s.rt_reflect)) {
                rt_bounce->CaptureScene(rt_scene_source ? rt_scene_source
                                                        : rt_scene_source_last,
                                        camera_motion->Depth(), eye_on);
            }
        }
#ifndef BB_PT_PUBLIC
        // Frames without a path record can also end the sampling mode.
        if (!rt_path_recorded && rt_bounce && rt_bounce->ConsumeRrLobeTransition()) {
            upscaler->ResetRayReconstructionHistory();
        }
#endif
        if (upscaler->Enabled()) {
            upscaler->OnDisplayPass(cb_descs[0].first ? cb_descs[0].first : last_colour_target);
        }
        // Report the completed frame before the next frame clears the tracing and upscale state.
        auto& settings = BbSettings::Get();
        bool nrd_ran = false;
#ifdef BB_NRD
        nrd_ran = rt_path_recorded && rt_bounce && rt_bounce->NrdRan();
        settings.rt_nrd_reflections_active = nrd_ran && rt_bounce->NrdReflectionsRan();
        settings.rt_nrd_problem =
            rt_path_recorded && rt_bounce ? rt_bounce->NrdProblem() : nullptr;
#endif
        const auto active_denoiser = BbSettings::FrameDenoiser(
            rt_path_recorded, rt_rr_guides_recorded, upscaler->RayReconstructionEvaluated(), nrd_ran);
        if (active_denoiser == BbSettings::ActiveDenoiser::Unfiltered) {
            rt_rr_frame_problem = upscaler->RayReconstructionProblem();
            if (!rt_rr_frame_problem) {
                rt_rr_frame_problem = "Ray Reconstruction did not process this frame.";
            }
        }
        settings.rt_rr_problem = rt_rr_frame_problem;
        settings.rt_active_denoiser = active_denoiser;
#ifdef BB_SHARC
        settings.rt_sharc_problem = rt_path_recorded && rt_bounce ? rt_bounce->SharcProblem() : nullptr;
        settings.rt_active_sharc = active_denoiser == BbSettings::ActiveDenoiser::RayReconstruction &&
                                   rt_bounce && rt_bounce->SharcUsed();
        settings.rt_active_sharc_shared =
            active_denoiser == BbSettings::ActiveDenoiser::RayReconstruction && rt_bounce &&
            rt_bounce->SharedSharcUsed();
#endif
#ifndef BB_PT_PUBLIC
        // If RR could not evaluate, the active denoiser already reports that fallback.
        const bool sampled = active_denoiser == BbSettings::ActiveDenoiser::RayReconstruction ||
                             active_denoiser == BbSettings::ActiveDenoiser::Nrd;
        settings.rt_active_light_sampling = sampled && rt_bounce ? rt_bounce->SamplingUsed()
                                                                : BbSettings::LightSampling::Standard;
        settings.post.graded = rt_grade_recorded;
        rt_grade_recorded = false;
#endif
        BbPtLog::ReportFrame(rt_cache->Map());
        camera_motion->OnDisplayPass(cb_descs[0].first);
        if (gbuffer_frame_extent[0] != 0) {
            gbuffer_main_extent = gbuffer_frame_extent;
        }
        gbuffer_frame_extent = {};
        rt_second_view = false;
        rt_second_view_extent = {};
        if ((rt_second_view_skipped != 0) != rt_second_view_skip_logged) {
            rt_second_view_skip_logged = rt_second_view_skipped != 0;
            std::printf("RT water: the game's mirror view's draws %s (%u last frame)\n",
                        rt_second_view_skip_logged ? "skipped" : "drawn again",
                        rt_second_view_skipped);
        }
        rt_second_view_skipped = 0;
        if (upscaler->OnFrameStart()) {
            object_motion->InvalidateHistory();
            camera_motion->InvalidateHistory();
        }
        camera_motion->SetJitter(upscaler->Jitter());
        upscaler->SetRayReconstructionGuides(nullptr); // set again by this frame's path tracing
        object_motion->OnFrameStart();
        pipeline_cache.NoteMotionFrame();
        if (rt_alpha) {
            // Textures of last frame's new alpha-tested entries, before their conversion.
            rt_alpha->Flush(rt_cache->Generation());
        }
        if (rt_albedo_tex) {
            // Textures of last frame's new entries with a known albedo.
            rt_albedo_tex->Flush(rt_cache->Generation());
        }
        {
            const RtCpuScope cpu{RtCpuProfile::CacheFrameStart};
            rt_cache->OnFrameStart();
        }
#ifndef BB_PT_PUBLIC
        // A map change can replace the geometry cache. Set both schedules after that reset.
        const bool stagger_indices =
            rt_cache->Active() && settings.rt_path && settings.rt_debug_stagger_indices;
        rt_cache->StaggerIndexChecks(stagger_indices);
        object_motion->StaggerIndexChecks(stagger_indices);
#endif
        // A change of light set can keep the geometry cache. Refresh hidden meshes and
        // glass before building the scene and drawing the first frame in the new area.
        const bool scope_changed = rt_marks && rt_marks->UpdateScope();
        const bool tracing = rt_cache->Active() && settings.rt_path;
        if (scope_changed && tracing) {
            rt_marks->Record();
            if (rt_hidden_generation == rt_cache->Generation()) {
                UpdateMarkedGlass();
            }
        }
        if (!tracing && rt_see_through) {
            rt_hidden_entries.clear();
            rt_hidden_meshes.clear();
            rt_see_through = false;
        }
        {
            const RtCpuScope cpu{RtCpuProfile::AccelFrameStart};
            rt_accel->OnFrameStart(tracing ? rt_marks.get() : nullptr);
        }
        // Opaque entries built on the GPU no longer need their world positions.
        rt_cache->ReleaseWorld();
        if (rt_cache->Active()) {
            RtCpuProfile::Get().NextFrame();
        }
        ReportRtSkips();
        rt_mask_image = {};
        rt_sun_valid = false;
        rt_camera_class_image = {};
        rt_dynamic_built = false;
        rt_dynamic_geometry = {};
        rt_ao_image = {};
        rt_ao_done = false;
        rt_bounce_done = false;
        rt_foliage_done = false;
        rt_marks_done = false;
        if (rt_hidden_generation != rt_cache->Generation()) {
            rt_hidden_entries.clear(); // another area's entries
            rt_hidden_meshes.clear();
            rt_scene_source_last = {};
        }
        rt_scene_source = {};
        rt_scene_copy_seen = false;
        rt_picture_captured = false;
        rt_mirror_views.clear();
        rt_post_picture = {};
        rt_combine_target = {};
        rt_fog_picture = {};
        if (rt_water_target && rt_bounce) {
            rt_bounce->NoteWaterUnshaded("no draw with a colour target after the water draws");
        }
        rt_water_target = {};
        rt_water_layer_target = {};
        rt_path_recorded = false;
        rt_rr_guides_recorded = false;
        rt_rr_frame_problem = nullptr;
        rt_albedo_image = {};
        rt_gb_diag = {};
        rt_gb_diag_extent = {};
        rt_diffuse_image = {};
        rt_specular_image = {};
        rt_g4_image = {};
        rt_g5_image = {};
        rt_baked_done = false;
        if (rt_baked) {
            rt_baked->OnFrameStart();
        }
        if (rt_bounce) {
            rt_bounce->OnFrameStart();
            rt_bounce->SetGameFogScale(1.0f); // Record sets the frame's value when it runs
        }
        NoteFrameStart();
        std::fflush(stdout); // so the log survives closing the window
        shadow_research_seen.clear();
        static const char* scene_debug = std::getenv("BB_SCENE_DEBUG");
        scene_debug_frame = scene_debug && std::remove(scene_debug) == 0;
        scene_targets->debug = scene_debug_frame;
    }
    ++rt_draws_since_start;
    bind_prepared = used_prepared;
    motion_draw = pipeline->GetGraphicsKey().motion_vectors;
    motion_geometry = 0;

    PrepareRenderState(pipeline);
    const auto& capture_key = pipeline->GetGraphicsKey();
    if (SkipOutputlessDraw(pipeline)) {
        bind_prepared = nullptr;
        ResetBindings(false);
        return;
    }
    // bbport: static G-buffer geometry for the RT cache (docs/RT_SHADOWS.md, "Static G-buffer
    // capture").
    rt_gbuffer = rt_cache->Active() && gbuffer_draw;
    rt_forward_pane_draw = false;
    if (capture_key.rt_capture && capture_key.mrt_mask == 1 && !capture_key.particle_light &&
        is_indexed && !rt_second_view && rt_cache->Active() && BbSettings::Get().rt_path &&
        db_desc.first && db_desc.first == camera_motion->Depth() &&
        regs.depth_control.depth_enable && regs.depth_control.depth_write_enable &&
        capture_key.blend_controls[0].enable) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        rt_forward_pane_draw =
            ps && Rt::IsForwardPane(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                                    ps->pgm_hash, regs.num_indices);
    }
    rt_draw = (rt_gbuffer || rt_forward_pane_draw) && is_indexed && capture_key.rt_capture;
    rt_constants_valid = false;
    rt_hide_draw = false;
    rt_hidden_instances.clear();
    rt_skip_light_draw = false;
    if (!rt_hidden_meshes.empty() && is_indexed) {
        const u32 glass_index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr glass_indices =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * glass_index_size;
        const auto& glass_vs = pipeline->GetStage(Shader::SwStage::Vertex);
        if (rt_hidden_meshes.contains(
                RtGlassMesh(glass_vs.pgm_hash, glass_indices, regs.num_indices))) {
            if (gbuffer_draw) {
                ++rt_glass_counts[0];
            } else {
                const bool scene = db_desc.first && db_desc.first == camera_motion->Depth();
                rt_hide_draw = scene;
                ++rt_glass_counts[scene ? 6 : 7];
                const auto* glass_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
                const u32 ps_hash = glass_ps ? u32(glass_ps->pgm_hash) : 0u;
                if (rt_glass_logged.insert(u64(ps_hash) << 1 | (scene ? 1u : 0u)).second) {
                    std::printf("RT glass: another pass draws a glass mesh: ps %08x, %d colour "
                                "targets, scene depth %d -> %s\n",
                                ps_hash, std::popcount(pipeline->GetGraphicsKey().mrt_mask),
                                int(scene), scene ? "left out" : "kept");
                }
            }
        }
    }
    if (rt_gbuffer && !rt_draw) {
        NoteRtSkip(pipeline, !is_indexed ? Rt::Skip::NotIndexed : Rt::Skip::Variant);
    }
    // bbport, path tracing (docs/RT_SHADOWS.md, "Path tracing v1"): the frame's RT passes hang
    // off the game's own draws, recognised by their pixel shaders (the G-buffer, the sun mask,
    // the AO merge, the ambient pass, the composite, the scene copies).
    // A second view with nothing in it draws no G-buffer but still runs its light passes before
    // the main G-buffer, and its composite must not start path tracing. Its ambient pass,
    // smaller than the scene, therefore starts the second view as well.
    // The second view's finished picture (its combine's target) is what the game's
    // forward-drawn water reflects. RtBounce::Record path traces over it.
    if (rt_bounce && !rt_second_view && cb_descs[0].first && gbuffer_main_extent[0] != 0) {
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const auto& target = texture_cache.GetImage(cb_descs[0].first);
        const std::array<u32, 2> extent{target.info.size.width, target.info.size.height};
        if (ps && u32(ps->pgm_hash) == RtBounce::AmbientShader &&
            (extent[0] < gbuffer_main_extent[0] || extent[1] < gbuffer_main_extent[1])) {
            rt_second_view = true;
            rt_second_view_extent = extent;
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::printf("RT: a second view's ambient pass %ux%u without a G-buffer (the "
                            "scene %ux%u) left out of RT\n",
                            extent[0], extent[1], gbuffer_main_extent[0], gbuffer_main_extent[1]);
            }
        }
    }
    if (rt_bounce && rt_second_view && cb_descs[0].first) {
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        if (ps && u32(ps->pgm_hash) == RtBounce::CombineShader && !rt_mirror_views.empty() &&
            !rt_mirror_views.back().picture) {
            rt_mirror_views.back().picture = cb_descs[0].first;
        }
    }
    // The water shader is replaced (RtBounce::WaterSurface()). A water draw that is not shaded
    // afterwards (path tracing or its water off, or the second view) uses the game's own shader
    // instead.
    const bool water_game_shader =
        pipeline->HasGameHandle() &&
        !(rt_bounce && rt_cache->Active() && RtBounce::WaterSurfaceShown() &&
          cb_descs[0].first && !rt_second_view);
#ifndef BB_PT_PUBLIC
    bool water_batch_draw = false;
#endif
    // With the RT scene off (path tracing off, F10) the menu's baked light debug switches (hide,
    // measure) still apply at the ambient pass, to compare the game's own light with path
    // tracing.
    if (rt_baked && !rt_cache->Active() && cb_descs[0].first && !rt_second_view) {
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const u32 ps_hash = ps ? u32(ps->pgm_hash) : 0;
        const auto& s = BbSettings::Get();
        if (ps_hash == RtBounce::SunMaskShader) {
            rt_mask_image = cb_descs[0].first;
        } else if (gbuffer_draw && RtGBufferTargetsFit() && cb_descs[4].first &&
                   cb_descs[5].first) {
            rt_albedo_image = cb_descs[2].first;
            rt_g4_image = cb_descs[4].first;
            rt_g5_image = cb_descs[5].first;
        } else if (ps_hash == RtBounce::AmbientShader && !rt_baked_done &&
                   (s.rt_hide_baked_diffuse || s.rt_hide_baked_specular || s.rt_measure_baked)) {
            rt_baked_done = true;
            rt_baked->Record({.albedo = rt_albedo_image,
                              .g4 = rt_g4_image,
                              .g5 = rt_g5_image,
                              .classes = rt_sun_class_image},
                             rt_mask_image, camera_motion->Depth(), camera_motion->CurrentView(),
                             rt_sun, {rt_constants[76], rt_constants[77], rt_constants[78]},
                             {.hide_diffuse = s.rt_hide_baked_diffuse,
                              .hide_specular = s.rt_hide_baked_specular,
                              .measure = s.rt_measure_baked,
                              .probe_u = s.probe_u,
                              .probe_v = s.probe_v});
        }
    }
    if (rt_bounce && rt_cache->Active()) {
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const u32 ps_hash = ps ? u32(ps->pgm_hash) : 0;
        const auto target = cb_descs[0].first;
        const bool water_shown = target && !rt_second_view && RtBounce::WaterSurfaceShown();
        const bool water_draw = water_shown && RtBounce::IsWaterShader(ps_hash);
#ifndef BB_PT_PUBLIC
        water_batch_draw = water_draw;
#endif
        const bool layer_draw = water_shown && ps_hash == RtBounce::WaterLayerShader;
        // Shade each batch before a different draw can touch its picture.
        if (rt_water_target && (!water_draw || target != rt_water_target)) {
            // Ray Reconstruction's guides still describe the floor under the water there. They
            // are patched to the water's while the picture holds the draws' raw surface.
            const bool water_guides = rt_rr_guides_recorded && RtTuning::WaterRrGuides;
            if (water_guides) {
                rt_rr_guides->PatchWater(rt_water_target, camera_motion->CurrentView());
            }
            rt_bounce->ShadeWaterSurface(
                rt_water_target, water_guides ? rt_rr_guides->Guides().diffuse_albedo
                                              : Dlss::Resource{});
            rt_water_target = {};
        }
        bool after_layer_copied = false;
        if (rt_water_layer_target && (!layer_draw || target != rt_water_layer_target)) {
            const bool copied = rt_bounce->CopyWaterLayer(rt_water_layer_target, true);
            after_layer_copied = copied && target == rt_water_layer_target;
            rt_water_layer_target = {};
        }
        if (layer_draw && !rt_water_layer_target) {
            rt_bounce->CopyWaterLayer(target, false);
            rt_water_layer_target = target;
        }
        if (water_draw && !rt_water_target) {
            rt_bounce->CopyWaterShoreline(target, after_layer_copied);
            rt_water_target = target;
        }
    }
    if (rt_bounce && rt_cache->Active() && cb_descs[0].first && !rt_second_view) {
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const u32 ps_hash = ps ? u32(ps->pgm_hash) : 0;
        // The G-buffer pass is complete by the first trace. This frame's animated meshes (player,
        // NPCs) then go into the dynamic BLAS and the TLAS, so rays see this frame's poses.
        const auto build_dynamic = [this] {
            if (!rt_dynamic_built) {
                rt_dynamic_built = true;
                rt_dynamic_geometry = rt_cache->RecordDynamic();
                rt_accel->BuildDynamic(rt_dynamic_geometry);
            }
        };
        // The light from the picture is captured at the draw after the game's scene copy. The
        // copy's image 0 (noted in BindTextures) is the finished HDR picture before post.
        // Eye adaptation measures that picture too. Its exposure and the glare go over the
        // scene copy's target before the first pass that reads it, so the game's bloom and
        // tone mapping both take the exposed picture.
        {
            const auto& s = BbSettings::Get();
            const bool eye = s.rt_gi_eye && s.rt_path;
            if (rt_bounce && rt_scene_source && ps_hash != RtBounce::SceneCopyShader) {
                if (s.rt_path && !rt_picture_captured &&
                    (RtTuning::LightFromPicture || eye || s.rt_reflect)) {
                    rt_bounce->CaptureScene(rt_scene_source, camera_motion->Depth(), eye);
                }
                rt_scene_source = {};
            }
            // The picture before the transparent effects is taken at the draw after the final
            // combine.
            if (ps_hash == RtBounce::CombineShader) {
                rt_combine_target = cb_descs[0].first;
                rt_fog_picture = rt_combine_target;
            } else if (rt_combine_target) {
                if (rt_bounce && s.rt_reflect) {
                    rt_bounce->CapturePreEffects(rt_combine_target);
                }
                rt_combine_target = {};
            }
            if (ps_hash == RtBounce::SceneCopyShader) {
                // Volumetric fog goes over the finished picture just before the game's scene
                // copy reads it: after the sky dome, the water, the mist sprites and the
                // effects. The sky dome is drawn after the combine and would overwrite fog
                // applied there.
                if (rt_fog_picture && rt_bounce && s.rt_path && s.rt_fog && s.rt_reflect) {
                    rt_bounce->ApplyFog(rt_fog_picture);
                }
                rt_fog_picture = {};
                ++rt_bounce->eye_copy_draws;
                rt_scene_copy_seen = true;
                rt_post_picture = cb_descs[0].first;
            } else if (rt_bounce && rt_post_picture && cb_descs[0].first != rt_post_picture) {
                const float glare = s.rt_path && s.rt_glare ? RtTuning::Glare : 0.0f;
                // Snapshot the look once so a live comparison cannot change it mid-pass.
                const auto grade = BbSettings::SceneGrade(s, rt_path_recorded);
#ifndef BB_PT_PUBLIC
                upscaler->SetPostSharpness(BbSettings::PostSharpness(s, rt_path_recorded));
#endif
                if (eye || glare > 0.0f || grade.Active()) {
                    // A valid grade request can still miss the scene target or its storage view.
                    const bool applied = rt_bounce->ApplyExposure(rt_post_picture, glare, grade);
#ifndef BB_PT_PUBLIC
                    rt_grade_recorded |= applied && grade.Active();
#endif
                }
                rt_post_picture = {};
            }
        }
        rt_gb_diag[2] += gbuffer_draw;
        if (ps_hash == RtBounce::SunMaskShader) {
            rt_mask_image = cb_descs[0].first;
        } else if (ps_hash == RtBounce::AoUpsampleShader) {
            rt_ao_image = cb_descs[0].first;
        } else if (ps_hash == RtBounce::AmbientShader) {
            rt_diffuse_image = cb_descs[0].first;
            rt_specular_image = cb_descs[1].first;
        } else if (gbuffer_draw && !RtGBufferTargetsFit()) {
            ++rt_gb_diag[3];
            // Another 5-target pass can follow the G-buffer (its target 0 is R16G16B16A16Sfloat).
            // The G-buffer's own targets are kept: with the other pass's targets path tracing
            // finds no normal and stops.
            if (rt_gbuffer_rejected.size() < 16 &&
                std::ranges::find(rt_gbuffer_rejected, ps_hash) == rt_gbuffer_rejected.end()) {
                rt_gbuffer_rejected.push_back(ps_hash);
                std::printf("RT G-buffer: 5-target draw ps %08x vs %08x left out of the "
                            "G-buffer targets: target 0 %s, target 2 %s\n",
                            ps_hash, u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash),
                            vk::to_string(texture_cache.GetImage(cb_descs[0].first)
                                              .info.pixel_format)
                                .c_str(),
                            cb_descs[2].first ? vk::to_string(texture_cache.GetImage(cb_descs[2].first)
                                                                  .info.pixel_format)
                                                    .c_str()
                                              : "none");
            }
        } else if (gbuffer_draw) {
            ++rt_gb_diag[4];
            rt_albedo_image = cb_descs[2].first;
            for (u32 slot = 0; slot < rt_gbuffer_targets.size(); ++slot) {
                rt_gbuffer_targets[slot] = cb_descs[slot].first;
            }
            if (cb_descs[4].first && cb_descs[5].first) {
                rt_g4_image = cb_descs[4].first;
                rt_g5_image = cb_descs[5].first;
            }
        }
        // The baked light the ambient pass is about to read is measured or hidden here.
        // Once path tracing owns both light targets (last frame's FINAL PATH overwrote them,
        // highlights included), the game's ambient and tiled lamp draws only compute light
        // that FINAL replaces, so they are skipped (docs/RT_SHADOWS.md, "The game's light
        // passes skipped"). The ambient pass initialises the targets, so they are cleared to
        // black in its place. The sun pass still draws onto them: the sky's light and the moon
        // live in it, and FINAL leaves sky pixels alone. With Path-traced highlights off
        // nothing is skipped and the game's own highlights are kept.
        // BB_RT_SKIP_LIGHTS isolates a crash: 0 skips nothing, 1 only the lamp draws (the
        // ambient pass still draws and initialises the targets, so no clears), 2 (default)
        // both.
        static const int skip_lights_mode = [] {
            const char* env = std::getenv("BB_RT_SKIP_LIGHTS");
            return env ? std::atoi(env) : 2;
        }();
        const bool path_owns = BbSettings::Get().rt_path && rt_bounce->PathOwnsLighting();
        const bool skip_ambient_draw = path_owns && skip_lights_mode >= 2;
        const bool skip_lamp_draws = path_owns && skip_lights_mode >= 1;
        if (rt_baked && ps_hash == RtBounce::AmbientShader && !rt_baked_done) {
            rt_baked_done = true;
            const auto& s = BbSettings::Get();
            // Path tracing replaces the baked light, so it is hidden from the ambient pass. With
            // the ambient draw skipped nothing reads it and the G4/G5 edits are skipped too. It
            // is hidden only while path tracing owns the lighting: when path tracing does not
            // run, the game's light is all there is.
            const bool full_gi = path_owns && !skip_ambient_draw;
            if (rt_sun_class_image && !rt_sun_class_logged) {
                rt_sun_class_logged = true;
                const auto& image = texture_cache.GetImage(rt_sun_class_image);
                int slot = -1;
                for (u32 i = 0; i < rt_gbuffer_targets.size(); ++i) {
                    if (rt_gbuffer_targets[i] == rt_sun_class_image) {
                        slot = int(i);
                    }
                }
                std::printf("RT baked: the sun pass's image 0 is G-buffer slot %d (-1: none), %s "
                            "%ux%u\n",
                            slot, vk::to_string(image.info.pixel_format).c_str(),
                            image.info.size.width, image.info.size.height);
            }
            rt_baked->Record({.albedo = rt_albedo_image,
                              .g4 = rt_g4_image,
                              .g5 = rt_g5_image,
                              .classes = rt_sun_class_image},
                             rt_mask_image, camera_motion->Depth(), camera_motion->CurrentView(),
                             rt_sun, {rt_constants[76], rt_constants[77], rt_constants[78]},
                             {.hide_diffuse = s.rt_hide_baked_diffuse || full_gi,
                              .hide_specular = s.rt_hide_baked_specular || full_gi,
                              .measure = s.rt_measure_baked,
                              .probe_u = s.probe_u,
                              .probe_v = s.probe_v});
        }
        // The game's screen-space sun shafts (a mask of the sun's disc and its radial blur,
        // added onto the scene colour) are skipped so the path-traced fog supplies the shafts.
        if (RtTuning::HideSunShafts && BbSettings::Get().rt_path &&
            (ps_hash == RtBounce::SunShaftMaskShader || ps_hash == RtBounce::SunShaftRaysShader)) {
            rt_skip_light_draw = true;
            if (!rt_sun_shaft_skip_logged) {
                rt_sun_shaft_skip_logged = true;
                std::printf("RT path: the game's sun shaft draws skipped (ps %08x mask, %08x "
                            "rays)\n",
                            RtBounce::SunShaftMaskShader, RtBounce::SunShaftRaysShader);
            }
        }
        if ((skip_ambient_draw && ps_hash == RtBounce::AmbientShader) ||
            (skip_lamp_draws && ps && ps->uses_rt_lamps)) {
            rt_skip_light_draw = true; // skipped at the draw, after its bindings (lamp records)
            if (rt_light_skip_logged != skip_lights_mode) {
                rt_light_skip_logged = skip_lights_mode;
                std::printf("RT path: the game's %s draws skipped (their light is replaced; "
                            "the sun pass stays: the sky and the moon)\n",
                            skip_ambient_draw ? "ambient and lamp" : "lamp");
            }
            if (ps_hash == RtBounce::AmbientShader) {
                const vk::ClearValue black = {
                    .color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
                for (u32 slot = 0; slot < 2; ++slot) {
                    if (cb_descs[slot].first) {
                        auto& image = texture_cache.GetImage(cb_descs[slot].first);
                        runtime.ClearImage(&image, {.base = {}, .extent = image.info.resources},
                                           black);
                    }
                }
            }
        } else if (!path_owns && ps_hash == RtBounce::AmbientShader &&
                   BbSettings::Get().rt_path && skip_lights_mode >= 1 &&
                   rt_light_skip_logged != 0) {
            rt_light_skip_logged = 0;
            std::printf("RT path: the game's light draws kept (path tracing did not own the "
                        "lighting last frame)\n");
        }
        const auto& settings = BbSettings::Get();
        // Mesh marks (and the menu's request) are recorded before the passes that read them.
        const auto record_marks = [this] {
            if (rt_marks && !rt_marks_done) {
                rt_marks_done = true;
                rt_marks->Record();
                if (rt_area_lights) {
                    rt_area_lights->Record();
                }
            }
        };
        // Path tracing has no AO (docs/RT_SHADOWS.md, "Path tracing without AO"): its paths
        // find the occlusion themselves, so the game's AO image is cleared to 1 (open) before
        // the AO merge and the lamp pass read it.
        if (rt_ao_image && !rt_ao_done && ps_hash == RtBounce::AoMergeShader &&
            settings.rt_path != (rt_ao_path_logged == 1)) {
            rt_ao_path_logged = settings.rt_path ? 1 : 0;
            std::printf("RT AO: path tracing %s: %s\n", settings.rt_path ? "on" : "off",
                        settings.rt_path ? "the game's AO cleared" : "the game's AO");
        }
        if (rt_ao_image && !rt_ao_done && ps_hash == RtBounce::AoMergeShader &&
            settings.rt_path) {
            rt_ao_done = true;
            auto& image = texture_cache.GetImage(rt_ao_image);
            const vk::ClearValue open = {.color = {.float32 = std::array<float, 4>{1, 1, 1, 1}}};
            runtime.ClearImage(&image, {.base = {}, .extent = image.info.resources}, open);
        }
        // Path tracing runs here (docs/RT_SHADOWS.md, "Path tracing v1"): the game's light pass
        // is done and its lamps were collected in BindBuffers. The traced light replaces the
        // game's diffuse light before the composite multiplies it by the albedo. The moon's
        // colour comes from RtBaked's scan of the sun pass. Reflections run in the same passes.
        if (rt_bounce && !rt_bounce_done && ps_hash == RtBounce::CompositeShader &&
            settings.rt_path) {
            rt_bounce_done = true;
            build_dynamic();
            record_marks();
            // Path-traced water (docs/RT_SHADOWS.md, "Water") is on when any mesh here is marked
            // Water. The shader finds the water pixels; the meshes stay solid in the TLAS,
            // since a fountain's water and stone can be one mesh. Likewise any mesh marked
            // Tinted window turns on the windows' light-through and small reflections
            // (docs/RT_SHADOWS.md, "Tinted windows"), and any mesh marked Not metal the
            // lookup of the mesh at pixels that count as metal.
            bool rt_water = false, rt_windows = false, rt_not_metal = false;
            if (rt_marks) {
                const auto& marks = rt_marks->EntryMarks();
                for (const u32 m : marks) {
                    rt_water = rt_water || (m & RtMeshMarks::Water) != 0;
                    rt_windows = rt_windows || (m & RtMeshMarks::TintedWindow) != 0;
                }
                const u32 not_metal = RtMeshMarks::NotMetal >> RtMeshMarks::MoreShift;
                for (const u32 m : rt_marks->EntryMore()) {
                    rt_not_metal = rt_not_metal || (m & not_metal) != 0;
                }
                rt_water = rt_water && settings.rt_water && settings.rt_reflect;
            }
            if (const auto rt = rt_accel->Current(); rt.valid) {
                if (const auto view = camera_motion->CurrentView(); view.valid) {
                    rt_accel->ReportOverlap({view.inv_view[3], view.inv_view[7], view.inv_view[11]});
                }
                const float sky = RtTuning::SkyLight;
                // Sharp highlights on metal: one amount for the shading and RR's roughness.
                const float sharp_metal =
                    settings.rt_sharp_metal ? RtTuning::SharpMetal : 0.0f;
                // Path-traced water covers marked water and wet ground's mirror ray. RR's
                // roughness for wet ground follows it.
                const bool traced_water = settings.rt_water && settings.rt_reflect;
                // DLSS Ray Reconstruction denoises the path tracing (docs/RT_SHADOWS.md, "DLSS
                // Ray Reconstruction"). Its guides are made from the G-buffer and handed to the
                // upscaler; the path tracer then writes its raw light. The menu shows why it
                // cannot run.
                // Snapshot the selector once. An RR frame and an NRD frame have different inputs.
                const int denoiser = settings.rt_path_denoiser.load();
                const bool wants_rr = settings.rt_path && denoiser == 1;
                rt_rr_frame_problem = wants_rr ? upscaler->RayReconstructionProblem() : nullptr;
                bool path_raw = false;
                if (wants_rr && !rt_rr_frame_problem) {
                    if (rt_rr_guides &&
                        rt_rr_guides->Record({.depth = camera_motion->Depth(),
                                              .normal = rt_gbuffer_targets[0],
                                              .gloss = rt_gbuffer_targets[1],
                                              .albedo = rt_gbuffer_targets[2],
                                              .specular = rt_gbuffer_targets[3]},
                                             camera_motion->CurrentView(), sharp_metal,
                                             traced_water ? RtTuning::WetGloss : 0.0f)) {
                        upscaler->SetRayReconstructionGuides(&rt_rr_guides->Guides());
                        path_raw = true;
                        rt_rr_guides_recorded = true;
                    } else {
                        rt_rr_frame_problem = "Ray Reconstruction guides are missing for this frame.";
                    }
                }
                if (path_raw != rt_rr_logged) {
                    rt_rr_logged = path_raw;
                    std::printf("RT RR: %s\n", path_raw ? "on: path tracing's raw light, "
                                                          "DLSS Ray Reconstruction denoises"
                                                        : "off");
                }
                // Bounce and reflection rays alpha test alpha-tested meshes, as shadow rays do
                // (the Foliage setting).
                const bool rt_alpha_hits =
                    rt_alpha && rt_alpha->Ready() && settings.rt_foliage;
                // Path tracing's sun is the area's sun mark, else the game's vector (RtSunMarks).
                // RtSunScan and RtBaked read the game's own light, so they keep the game's.
                // rt_view is the menu's pointer ray (rt_sun_pick_u/v), computed as rt_bounce.comp's
                // ViewDirection without the jitter. Without the camera it is the view's centre
                // ray (clip x = clip y = 0, rows 0 and 1 of floats 200-215).
                const float* r = rt_constants.data() + 200;
                std::array<float, 3> rt_view{r[1] * r[6] - r[2] * r[5], r[2] * r[4] - r[0] * r[6],
                                             r[0] * r[5] - r[1] * r[4]};
                if (rt_view[0] * r[12] + rt_view[1] * r[13] + rt_view[2] * r[14] < 0.0f) {
                    rt_view = {-rt_view[0], -rt_view[1], -rt_view[2]};
                }
                const auto cam = camera_motion->CurrentView();
                const bool cam_ok = cam.valid && cam.proj[0] != 0.0f && cam.proj[1] != 0.0f;
                const float* iv = cam.inv_view.data();
                const float cam_z = cam.proj[3] > 0.0f ? -1.0f : 1.0f; // ViewDirection's z sign
                if (cam_ok) {
                    const float x = 2.0f * settings.rt_sun_pick_u - 1.0f;
                    const float y = 1.0f - 2.0f * settings.rt_sun_pick_v;
                    const float v[3] = {x * cam_z / cam.proj[0], y * cam_z / cam.proj[1], cam_z};
                    for (int i = 0; i < 3; ++i) {
                        rt_view[i] = iv[i * 4] * v[0] + iv[i * 4 + 1] * v[1] + iv[i * 4 + 2] * v[2];
                    }
                    const float length = std::sqrt(rt_view[0] * rt_view[0] +
                                                   rt_view[1] * rt_view[1] +
                                                   rt_view[2] * rt_view[2]);
                    for (float& c : rt_view) {
                        c /= length;
                    }
                }
                // The area and its time of day key the per-area settings.
                const u32 rt_area = rt_cache->Map();
                const int rt_area_time = rt_cache->MapTime();
                if (rt_area != 0) {
                    BbSettings::Get().rt_area_time = rt_area_time;
                }
                const auto rt_sun_traced =
                    rt_sun_valid ? rt_sun_marks.Apply(
                                       rt_area, rt_area_time,
                                       rt_sun, rt_view,
                                       {rt_constants[183], rt_constants[187], rt_constants[191]})
                                 : rt_sun_marks.Unmarked(rt_sun);
                // The area's sky (RtSkyMarks) is keyed like the sun marks, by the area and the
                // game's vector (its last value when this frame has none). The area comes from
                // the geometry cache (the first map of the load): the runtime's current map
                // reads 0 once a neighbour map joins.
                const auto rt_sky = rt_sky_marks.Apply(rt_area, rt_area_time, rt_sun,
                                                       rt_bounce->GameSkyColour());
                // The volumetric fog's look in this area (RtAreaFog): the ini's values with the
                // area's own over them.
                auto rt_fog =
                    rt_area_fog.Apply(rt_area, rt_area_time, BbSettings::DefaultFogLook());
                // Override only this frame. Turning the option off restores the current area's
                // fog and haze, including any change of area or time of day in the meantime.
                BbSettings::ApplyGameFogOverride(rt_fog, settings.rt_keep_game_fog.load());
                // Keep the area's fog look intact and disable its mist sources for this frame.
                const bool reactive_mist = settings.rt_reactive_mist.load(std::memory_order_relaxed);
                // The menu's sun circle is the sun's disc on screen: its centre and a point on its
                // rim, projected as ViewToPixel does. The view's rotation is orthonormal, so
                // world to view is its transpose. -1 means behind the camera.
                {
                    const auto to_screen = [&](const std::array<float, 3>& d, float& u,
                                               float& v) {
                        const float vx = iv[0] * d[0] + iv[4] * d[1] + iv[8] * d[2];
                        const float vy = iv[1] * d[0] + iv[5] * d[1] + iv[9] * d[2];
                        const float vz = iv[2] * d[0] + iv[6] * d[1] + iv[10] * d[2];
                        if (!cam_ok || vz * cam_z < 0.01f) {
                            u = v = -1.0f;
                            return;
                        }
                        u = 0.5f + 0.5f * vx * cam.proj[0] / vz;
                        v = 0.5f - 0.5f * vy * cam.proj[1] / vz;
                    };
                    auto d = rt_sun_traced.direction;
                    const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                    for (float& c : d) {
                        c /= std::max(length, 1e-6f);
                    }
                    // A unit vector across the disc: level (d x up), or +x for a sun straight up.
                    std::array<float, 3> side{-d[2], 0.0f, d[0]};
                    const float side_length = std::sqrt(side[0] * side[0] + side[2] * side[2]);
                    side = side_length > 1e-3f
                               ? std::array<float, 3>{side[0] / side_length, 0.0f,
                                                      side[2] / side_length}
                               : std::array<float, 3>{1.0f, 0.0f, 0.0f};
                    const float half = 0.5f * rt_sun_traced.size * 3.14159265f / 180.0f;
                    std::array<float, 3> rim;
                    for (int i = 0; i < 3; ++i) {
                        rim[i] = std::cos(half) * d[i] + std::sin(half) * side[i];
                    }
                    float du, dv, ru, rv;
                    to_screen(d, du, dv);
                    to_screen(rim, ru, rv);
                    auto& out = BbSettings::Get();
                    out.rt_sun_disc_u = du;
                    out.rt_sun_disc_v = dv;
                    out.rt_sun_rim_u = ru;
                    out.rt_sun_rim_v = rv;
                }
                // Each mirror view's water plane lies halfway between the main camera and the
                // view's camera, which is straight below it when the plane is level.
                std::vector<RtBounce::Options::Mirror> rt_mirrors;
                {
                    const std::array<float, 3> eye{rt_constants[183], rt_constants[187],
                                                   rt_constants[191]};
                    std::string signature;
                    for (const auto& v : rt_mirror_views) {
                        const float dx = eye[0] - v.eye[0], dz = eye[2] - v.eye[2];
                        const bool level =
                            v.eye_valid && dx * dx + dz * dz < 0.01f && eye[1] > v.eye[1];
                        const float plane = 0.5f * (eye[1] + v.eye[1]);
                        if (v.picture && level && RtTuning::WaterMirror) {
                            rt_mirrors.push_back({.picture = v.picture,
                                                  .plane_y = plane,
                                                  .undrawn = SkipSecondView()});
                        }
                        char part[96];
                        std::snprintf(part, sizeof(part), " [plane %.1f, picture %u%s]",
                                      v.eye_valid ? plane : 0.0f, u32(v.picture.index),
                                      !v.picture ? ", no picture" : !level ? ", not level" : "");
                        signature += part;
                    }
                    if (signature != rt_mirror_signature && rt_mirror_logged < 300) {
                        ++rt_mirror_logged;
                        rt_mirror_signature = signature;
                        std::printf("RT water: frame's mirror views %zu:%s (main camera %.2f "
                                    "%.2f %.2f)\n",
                                    rt_mirror_views.size(), signature.c_str(), eye[0], eye[1],
                                    eye[2]);
                    }
                }
                if (!rt_albedo_image && rt_gb_diag_logged < 300) {
                    char line[256];
                    std::snprintf(line, sizeof(line),
                                  "%u 5-target draws with a depth (%ux%u to %ux%u), %u in a "
                                  "second view, %u reached RT, %u left out by format, %u taken; "
                                  "the scene %ux%u, second view now %d",
                                  rt_gb_diag[0], rt_gb_diag_extent[0], rt_gb_diag_extent[1],
                                  rt_gb_diag_extent[2], rt_gb_diag_extent[3], rt_gb_diag[1],
                                  rt_gb_diag[2], rt_gb_diag[3], rt_gb_diag[4],
                                  gbuffer_main_extent[0], gbuffer_main_extent[1],
                                  int(rt_second_view));
                    if (line != rt_gb_diag_signature) {
                        ++rt_gb_diag_logged;
                        rt_gb_diag_signature = line;
                        std::printf("RT G-buffer: no albedo this frame: %s (camera %.2f %.2f "
                                    "%.2f); %s; %u draws since\n",
                                    line, rt_constants[183], rt_constants[187], rt_constants[191],
                                    rt_frame_start_info.c_str(), rt_draws_since_start);
                    }
                }
                // The shot log: each camera cut (cutscenes) prints the cut and what the cache
                // did in the shot it ends. Path tracing's history and DLSS carry over a cut.
                if (const auto view = camera_motion->CurrentView(); view.valid) {
                    constexpr float Degrees = 57.29578f;
                    const auto& m = view.inv_view;
                    const auto& p = rt_shot_view;
                    const float dx = m[3] - p[3], dy = m[7] - p[7], dz = m[11] - p[11];
                    const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const float facing = m[2] * p[2] + m[6] * p[6] + m[10] * p[10];
                    const float turned = std::acos(std::clamp(facing, -1.0f, 1.0f)) * Degrees;
                    const float fov = camera_motion->VerticalFov() * Degrees;
                    const u64 frame = rt_cache->Frame();
                    const bool resumed = !rt_shot_valid || frame > rt_shot_frame + 1;
                    if ((resumed || moved > 2.0f || turned > 40.0f ||
                         std::abs(fov - rt_shot_fov) > 2.0f) &&
                        rt_shots_logged < 3000) {
                        ++rt_shots_logged;
                        // Wall time, to match the line with a screenshot.
                        const std::time_t now = std::time(nullptr);
                        std::tm local{};
#ifdef _WIN32
                        localtime_s(&local, &now);
#else
                        localtime_r(&now, &local);
#endif
                        std::printf("RT shot: %02d:%02d:%02d frame %llu %s: moved %.1f m, turned "
                                    "%.0f deg, fov %.1f -> %.1f deg; camera (%.1f %.1f %.1f) "
                                    "facing (%.2f %.2f %.2f); the shot before: sun %s, %u lamps "
                                    "drawn of %u traced, %s\n",
                                    local.tm_hour, local.tm_min, local.tm_sec,
                                    (unsigned long long)frame,
                                    !rt_shot_valid ? "first traced camera"
                                    : resumed      ? "traced again"
                                                   : "camera cut",
                                    moved, turned, rt_shot_fov, fov, m[3], m[7], m[11], -m[2],
                                    -m[6], -m[10], rt_sun_valid ? "traced" : "not traced",
                                    rt_bounce->Lamps().first, rt_bounce->Lamps().second,
                                    rt_cache->TakeShotReport().c_str());
                    }
                    rt_shot_view = m;
                    rt_shot_fov = fov;
                    rt_shot_valid = true;
                    rt_shot_frame = frame;
                }
                rt_cache->NoteTrace(camera_motion->Depth() ? camera_motion->Depth().index : ~0u);
                rt_path_recorded = rt_bounce->Record(
                    rt_diffuse_image, rt_albedo_image, camera_motion->Depth(),
                    camera_motion->CurrentView(), rt.tlas,
                    {.object_motion = object_motion.get(),
                     .bounces = u32(settings.rt_bounce_count),
                     .lamp_rays = u32(std::clamp(settings.rt_lamp_rays.load(), 0, 2)),
                     .remove_player_light = settings.rt_player_light_off,
                     .core_characters = settings.rt_lamp_core_characters,
                     .particle_reference = RtTuning::ParticleReference,
                     .particle_largest = RtTuning::SmokeBoost,
                     .particle_light_colour = settings.rt_lit_sprite_tint,
                     .particle_debug = settings.rt_particle_debug,
                     .light_sprites = settings.rt_light_sprites,
                     .hide_lamps = settings.rt_lamps_hidden,
                     .lamps = true,
                     .sun = rt_sun_valid,
                     .sky = true,
#ifndef BB_PT_PUBLIC
                     .sky_by_direction =
                         RtTuning::SkyByDirection && settings.rt_debug_directional_sky.load(),
#else
                     .sky_by_direction = RtTuning::SkyByDirection,
#endif
                     .sun_direction = rt_sun_traced.direction,
                     .sun_brightness = rt_sun_traced.brightness,
                     .sky_light = {RtBounce::SkyLight[0] * sky * rt_sky.brightness,
                                   RtBounce::SkyLight[1] * sky * rt_sky.brightness,
                                   RtBounce::SkyLight[2] * sky * rt_sky.brightness},
                     .sky_colour = rt_sky.colour,
                     .sky_colour_set = rt_sky.colour_set,
                     .sky_horizon = rt_sky.horizon,
                     .sky_overhead = rt_sky.overhead,
                     .sun_light = rt_baked ? rt_baked->SunLight() : vk::Buffer{},
                     .camera_classes = !settings.rt_gi_camera_light_off ? rt_camera_class_image
                                                                       : VideoCore::ImageId{},
                     .camera_class_count =
                         rt_baked && !settings.rt_gi_camera_light_off
                             ? rt_baked->CameraLightClasses()
                             : 0,
                     .cache_generation = rt_cache->Generation(),
                     .mark_revision = rt_marks ? rt_marks->LightingRevision() : 0,
#ifndef BB_PT_PUBLIC
                     .glass_coverage = rt_accel->GlassCoveragePending()
                                           ? nullptr
                                           : &rt_accel->GlassCoverage(),
#endif
                     .probe_u = settings.probe_u,
                     .probe_v = settings.probe_v,
                     .surface_table = rt_cache->SurfaceTable(),
                     .albedo_view = rt_albedo_tex && rt_albedo_tex->Ready()
                                        ? rt_albedo_tex->View()
                                        : vk::ImageView{},
                     .albedo_sampler = rt_albedo_tex && rt_albedo_tex->Ready()
                                           ? rt_albedo_tex->Sampler()
                                           : vk::Sampler{},
                     .alpha_table = rt_alpha_hits ? rt_cache->AlphaTable() : vk::Buffer{},
                     .alpha_view = rt_alpha_hits ? rt_alpha->View() : vk::ImageView{},
                     .alpha_sampler = rt_alpha_hits ? rt_alpha->Sampler() : vk::Sampler{},
#ifndef BB_PT_PUBLIC
                     .cutout_geometry = rt_cache.get(),
                     .cutout_textures = rt_alpha.get(),
#endif
                     .dynamic_surface = {rt_dynamic_geometry.surface_row,
                                         rt_dynamic_geometry.surface_rows,
                                         rt_dynamic_geometry.indices},
                     .albedo_debug = settings.rt_albedo_debug,
                     .normal = rt_gbuffer_targets[0],
                     .gloss = rt_gbuffer_targets[1],
                     .specular_colour = rt_gbuffer_targets[3],
                     .specular = rt_specular_image,
                     .measure_material = settings.rt_measure_baked,
                     .reflect = settings.rt_reflect,
                     .reflect_strength = settings.rt_reflect_strength,
                     .reflect_rays = u32(settings.rt_reflect_rays),
                     .extra_rough = settings.rt_extra_rough,
                     .reflect_only = settings.rt_reflect_only,
#ifndef BB_PT_PUBLIC
                     .stable_reflections = settings.rt_debug_stable_reflections,
#endif
                     .reflect_origins = settings.rt_precise_reflection_origins.load(),
#ifndef BB_PT_PUBLIC
                     .reject_self_floor = settings.rt_debug_reject_self_floor,
#endif
                     .precise_ray_origins = settings.rt_precise_ray_origins.load(),
                     .reflect_metal =
                         settings.rt_metal_reflections ? RtTuning::MetalReflections : 0.0f,
                     .sharp_metal = sharp_metal,
                     .show_glass = settings.rt_glass_show,
                     .see_through = settings.rt_glass_see_through &&
                                    settings.rt_glass_through,
                     .glass_reflect = settings.rt_glass_reflect,
                     .glass_clear = RtTuning::GlassClarity,
                     .glass_grime = settings.rt_glass_grime,
                     .mirror_reflect = RtTuning::MirrorReflect,
                     .sharp = settings.rt_reflect_sharp,
                     .reflect_bounces = u32(settings.rt_reflect_bounces),
                     .glass_refraction =
                         settings.rt_glass_refraction_on ? RtTuning::GlassThicknessMetres : 0.0f,
                     .restart = BbSettings::Get().rt_path_restart.exchange(false),
                     .path = settings.rt_path,
                     .moon_size = rt_sun_traced.size,
                     .close_bounces = settings.rt_close_bounces,
                     .half_bounce = settings.rt_half_bounce,
                     .extra_indirect = settings.rt_extra_indirect,
                     .water = traced_water,
                     .water_marked = rt_water,
                     .remove_fill_lights = settings.rt_fill_lights_off,
                     .fog = {.on = settings.rt_fog && settings.rt_path && settings.rt_reflect,
                             .quality = u32(std::clamp(settings.rt_fog_quality.load(), 0,
                                                       BbSettings::FogQualityCount - 1)),
                             .reactive_mist = reactive_mist,
                             .physics = settings.rt_fog_physics.load(std::memory_order_relaxed),
#ifndef BB_PT_PUBLIC
                             .local_flow = settings.rt_debug_local_fog_flow.load(
                                 std::memory_order_relaxed),
                             .slow_offscreen_light = settings.rt_debug_slow_offscreen_fog_light.load(
                                 std::memory_order_relaxed),
                             .pair_near_layers = settings.rt_debug_pair_near_fog_layers.load(
                                 std::memory_order_relaxed),
                             .parallel_filter = settings.rt_debug_parallel_fog_filter.load(
                                 std::memory_order_relaxed),
                             .gpu_counters = settings.rt_debug_gpu_fog_counters.load(
                                 std::memory_order_relaxed),
#endif
                             .density = rt_fog[BbSettings::FogLook::Density],
                             .puff_density =
                                 reactive_mist ? rt_fog[BbSettings::FogLook::PuffDensity] : 0.0f,
                             .height = rt_fog[BbSettings::FogLook::Height],
                             .wind = rt_fog[BbSettings::FogLook::Wind],
                             .forward = rt_fog[BbSettings::FogLook::Forward],
                             .forward_share = rt_fog[BbSettings::FogLook::ForwardShare],
                             .ambient = rt_fog[BbSettings::FogLook::Ambient],
                             .sun = rt_fog[BbSettings::FogLook::Moon],
                             .lamps = rt_fog[BbSettings::FogLook::Lamps],
                             .distance = rt_fog[BbSettings::FogLook::Distance],
                             .colour = {rt_fog[BbSettings::FogLook::ColourR],
                                        rt_fog[BbSettings::FogLook::ColourG],
                                        rt_fog[BbSettings::FogLook::ColourB]},
                             .rest = settings.rt_fog_rest.load(),
                             .view = u32(std::clamp(settings.rt_fog_view.load(), 0, 5)),
                             .source = reactive_mist ? RtTuning::FogSource : 0u,
                             .smoke_amount = rt_fog[BbSettings::FogLook::SmokeAmount],
                             .window_beam = rt_fog[BbSettings::FogLook::WindowBeam],
                             .beam_dust = rt_fog[BbSettings::FogLook::BeamDust],
                             .shape_fill = rt_fog[BbSettings::FogLook::ShapeFill],
                             .mist_height = rt_fog[BbSettings::FogLook::MistHeight],
                             .game = rt_fog[BbSettings::FogLook::GameFog],
                             .wind_follow = rt_fog[BbSettings::FogLook::WindFollow],
                             .detail = rt_fog[BbSettings::FogLook::Detail],
                             .wisp_style = u32(rt_fog[BbSettings::FogLook::WispStyle]),
                             .mist_detail = rt_fog[BbSettings::FogLook::MistDetail],
                             .mist_detail_size = rt_fog[BbSettings::FogLook::MistDetailSize],
                             .worley = rt_fog[BbSettings::FogLook::Worley] != 0.0f,
                             .stringy = rt_fog[BbSettings::FogLook::Stringy],
                             .level_density =
                                 reactive_mist ? rt_fog[BbSettings::FogLook::LevelDensity] : 0.0f,
                             .level_reach = rt_fog[BbSettings::FogLook::LevelReach],
                             .level_height = rt_fog[BbSettings::FogLook::LevelHeight],
                             .level_offset = rt_fog[BbSettings::FogLook::LevelOffset],
                             .level_wind = rt_fog[BbSettings::FogLook::LevelWind],
                             .level_dense = rt_fog[BbSettings::FogLook::LevelDense],
                             .area = rt_cache->Map(),
                             .far_haze = {.density = rt_fog[BbSettings::FogLook::FarDensity],
                                          .start = rt_fog[BbSettings::FogLook::FarStart],
                                          .height = rt_fog[BbSettings::FogLook::FarHeight],
                                          .cover = rt_fog[BbSettings::FogLook::FarMax],
                                          .sky = rt_fog[BbSettings::FogLook::FarSky],
                                          .sun = rt_fog[BbSettings::FogLook::FarSun],
                                          .lights = rt_fog[BbSettings::FogLook::FarLights],
                                          .colour = {rt_fog[BbSettings::FogLook::FarColourR],
                                                     rt_fog[BbSettings::FogLook::FarColourG],
                                                     rt_fog[BbSettings::FogLook::FarColourB]},
                                          .floor_set =
                                              rt_fog[BbSettings::FogLook::FarFloorOn] != 0.0f,
                                          .floor = rt_fog[BbSettings::FogLook::FarFloor],
                                          .over_sky = rt_fog[BbSettings::FogLook::FarOverSky]}},
                     .windows_marked = rt_windows,
                     .not_metal_marked = rt_not_metal,
                     .mirrors = rt_mirrors,
                     .path_view = u32(std::clamp(settings.rt_path_view.load(), 0, 5)),
                     .path_raw = path_raw,
#ifdef BB_NRD
                     .path_nrd = denoiser == 2,
#endif
                     // Light through leaves, for all lights and for bounces too.
                     .leaf_through = settings.rt_leaf_light && settings.rt_foliage
                                         ? RtTuning::LeafTransmission
                                         : 0.0f,
                     .foliage_solid = settings.rt_foliage_solid && settings.rt_foliage,
                     .foliage_votes = rt_foliage ? rt_foliage->FoliageVotesAddress() : 0,
                     .mesh_marks = rt_marks ? rt_marks->Address() : 0,
                     .entry_rasters = rt_accel->RasterTableAddress(),
                     // The lights placed in the area (its long distance lights first), then the
                     // meshes marked Point light, which are lamps while they are in the scene.
                     .point_lights = [this] {
                         auto lights = rt_area_lights ? rt_area_lights->Lights()
                                                      : std::vector<RtMeshMarks::PointLightAt>{};
                         if (rt_marks) {
                             const auto marked = rt_marks->PointLights();
                             lights.insert(lights.end(), marked.begin(), marked.end());
                         }
                         return lights;
                     }(),
                     .window_lights = rt_marks ? rt_marks->WindowLights()
                                               : std::vector<RtMeshMarks::WindowLightAt>{}});
#ifndef BB_PT_PUBLIC
                if (rt_bounce->ConsumeRrLobeTransition()) {
                    upscaler->ResetRayReconstructionHistory();
                }
#endif
#ifdef BB_SHARC
                if (path_raw && rt_path_recorded &&
                    (rt_bounce->SharcUsed() != settings.rt_active_sharc.load() ||
                     rt_bounce->SharedSharcUsed() != settings.rt_active_sharc_shared.load())) {
                    upscaler->ResetRayReconstructionHistory();
                }
#endif
                // Ray Reconstruction's last guide comes from the reflections just traced: the
                // distance to each pixel's reflection.
                if (path_raw && RtTuning::RrHitDistance) {
                    rt_rr_guides->SetSpecularHitDistance(rt_bounce->SpecularHitDistance(),
                                                         *camera_motion);
                }
            }
            // Probe (docs/RT_SHADOWS.md, "Lamps off screen, lamp glow"): every 1200 frames, logs
            // the cached meshes around each known lamp (box within 1 m of it, under 4 m across)
            // with their pixel shaders. This shows what a fireplace or lantern is drawn with.
            static u64 lamp_probe_frames = 0;
            ++lamp_probe_frames;
            // The lamp-housing watch (RtAccel::WatchLamps) gets the lamp set every 60 frames;
            // each TLAS build logs a change.
            if (lamp_probe_frames % 60 == 0) {
                rt_accel->WatchLamps(rt_bounce->KnownLampPositions());
            }
            if (lamp_probe_frames % 1200 == 0) {
                const auto entries = rt_cache->Entries();
                const auto lamps = rt_bounce->KnownLampPositions();
                for (size_t l = 0; l < lamps.size(); ++l) {
                    std::string line;
                    u32 found = 0;
                    for (u32 e = 0; e < entries.size(); ++e) {
                        const auto& entry = entries[e];
                        if (!entry.bounded || entry.dynamic) {
                            continue;
                        }
                        float gap = 0.0f, extent = 0.0f;
                        for (int k = 0; k < 3; ++k) {
                            const float d = std::max({entry.min[k] - lamps[l][k], 0.0f,
                                                      lamps[l][k] - entry.max[k]});
                            gap += d * d;
                            extent = std::max(extent, entry.max[k] - entry.min[k]);
                        }
                        if (gap > 1.0f || extent > 4.0f || found >= 12) {
                            continue;
                        }
                        ++found;
                        char item[96];
                        std::snprintf(item, sizeof(item), " [%u ps %08x %u tri %.2f m%s%s]", e,
                                      u32(entry.pixel_shader), entry.indices / 3, extent,
                                      entry.alpha ? " alpha" : "", gap == 0.0f ? " around" : "");
                        line += item;
                    }
                    std::printf("RT lamps: near lamp %zu (%.2f %.2f %.2f):%s\n", l, lamps[l][0],
                                lamps[l][1], lamps[l][2], line.c_str());
                }
            }
            // Marked glass goes into the TLAS as glass.
            rt_accel->SetGlassThrough(settings.rt_glass_through);
            // When a GPU-placed mesh moves (a door swings open), see-through glass inside its
            // old box moves with it, but the glass's draws are left out and so never captured
            // again. Such entries are recaptured; the new placement's mark makes it glass
            // again.
            for (const auto& box : rt_cache->TakeMovedBoxes()) {
                const auto entries = rt_cache->Entries();
                for (size_t i = 0; i < rt_hidden_entries.size() && i < entries.size(); ++i) {
                    const auto& e = entries[i];
                    if (!rt_hidden_entries[i] || e.evicted || !e.bounded) {
                        continue;
                    }
                    bool inside = true;
                    for (int k = 0; k < 3; ++k) {
                        inside = inside && e.min[k] >= box[k] - 0.1f &&
                                 e.max[k] <= box[3 + k] + 0.1f;
                    }
                    if (inside) {
                        std::printf("RT glass: entry %zu moved with the GPU-placed mesh around it "
                                    "(box (%.1f %.1f %.1f)-(%.1f %.1f %.1f)): recaptured\n",
                                    i, e.min[0], e.min[1], e.min[2], e.max[0], e.max[1],
                                    e.max[2]);
                        rt_cache->Recapture(u32(i));
                    }
                }
            }
            UpdateMarkedGlass();
            if (rt_see_through && rt_cache->Frame() >= rt_glass_next_log) {
                rt_glass_next_log = rt_cache->Frame() + 300;
                const auto& n = rt_glass_counts;
                std::printf("RT glass: see-through: %zu meshes; G-buffer draws of them %u (entry "
                            "hidden %u, left out %u, drawn to capture %u, instanced %u, not "
                            "cached %u); other passes' draws left out %u, kept %u\n",
                            rt_hidden_meshes.size(), n[0], n[1], n[2], n[3], n[4], n[5], n[6],
                            n[7]);
                rt_glass_counts = {};
            }
        }
        // After the G-buffer, RtFoliage records the opaque foliage votes (path tracing's leaves),
        // the meshes not in the picture (far LOD left around the detailed pieces) and the mesh
        // under the cursor (Mesh marks).
        if (rt_foliage && !rt_foliage_done && ps_hash == RtBounce::CompositeShader && rt_alpha &&
            rt_alpha->Ready()) {
            rt_foliage_done = true;
            record_marks();
            if (const auto rt = rt_accel->Current(); rt.valid) {
                rt_foliage->Record({.depth = camera_motion->Depth(), .albedo = rt_albedo_image},
                                   camera_motion->CurrentView(),
                                   {.probe_u = settings.probe_u,
                                    .probe_v = settings.probe_v,
                                    .pick_target = settings.rt_pick_target,
                                    .highlight = BbMeshHighlight::Get().menu_open
                                                     ? int(settings.rt_probe_entry)
                                                     : -1,
                                    .tlas = rt.tlas,
                                    .alpha_table = rt_cache->AlphaTable(),
                                    .alpha_view = rt_alpha->View(),
                                    .alpha_sampler = rt_alpha->Sampler(),
                                    .generation = rt_cache->Generation()});
            }
        }
    }
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first, viewport.xscale * 2,
                         viewport.yscale * 2);
    }
    const PreparedDraw* draw_prepared = bind_prepared;
    // bbport: vertex and index buffers are resolved while the helper binds textures (their
    // commands are recorded after BeginRendering, as before).
    draw_inputs = {pipeline, draw_prepared, index_offset, is_indexed, true, false};
    const bool bound = BindResources(pipeline);
    bind_prepared = nullptr; // indirect draws and dispatches bind without prepared sharps
    const bool inputs_resolved = draw_inputs.resolved;
    draw_inputs.pending = false;
    if (!bound) {
        return;
    }
    // bbport, "Skip the game's water view" (docs/RT_SHADOWS.md, "The water's mirror view not
    // drawn"): with path-traced water reflections, the second view's draws (those into targets
    // of its size: its G-buffer, lights, composite and combine) are bound but not recorded.
    // Binding notes the view's camera and picture; RtBounce's MIRROR pass fills the picture.
    if (rt_second_view && rt_bounce && cb_descs[0].first && SkipSecondView()) {
        const auto& target = texture_cache.GetImage(cb_descs[0].first);
        if (target.info.size.width == rt_second_view_extent[0] &&
            target.info.size.height == rt_second_view_extent[1]) {
            ++rt_second_view_skipped;
            // End as a recorded draw does: flush its layout changes and release its bound images
            // and buffers. The binding lists are fixed-size and would overflow otherwise.
            if (needs_barrier) {
                runtime.FlushBarriers();
            }
            ResetBindings(false);
            return;
        }
    }
    auto state = BeginRendering(pipeline);
    bool full_water_color = false;
#ifndef BB_PT_PUBLIC
    vk::Pipeline water_color_handle{};
    if (water_batch_draw) {
        // A second target follows the same depth and coverage tests as the water. Keep the
        // primary target intact so a mixed batch can still use its packed color throughout.
        const vk::Pipeline precise = pipeline->WaterColorHandle();
        const bool eligible = precise && !water_game_shader && state.num_color_attachments == 1 &&
                              state.color_attachments[0].image_view && state.num_layers == 1 &&
                              !ui_pass.active;
        if (const auto view = rt_bounce->WaterColorAttachment(cb_descs[0].first, eligible,
                                                             state.width, state.height)) {
            state.color_attachments[1] = {
                .image_view = view, .image_layout = vk::ImageLayout::eGeneral, .is_clear = 0};
            state.num_color_attachments = 2;
            full_water_color = true;
            water_color_handle = precise;
        }
    }
#endif

    if (!inputs_resolved) {
        ResolveVertexBuffers(pipeline, draw_prepared);
        if (is_indexed) {
            ResolveIndexBuffer(index_offset);
        }
    }
    EmitVertexBuffers();
    if (is_indexed) {
        EmitIndexBuffer();
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    // Low 16 bits: object motion, high 16 bits: RT capture (runtime_info.h). Every variant
    // that reads it gets a value for this draw.
    push_data.motion_param = 0;
    motion_still = 0;
    if (motion_draw && motion_geometry) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [base_vertex, first_instance] =
            GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
        const u32 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr index_address = is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
        // Without a character-size skeleton the draw is gated on its bone palette changing
        // since last frame (model constants follow the camera, the palette does not). The
        // check comes first: most gated draws are static world pieces with long index lists.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        bool gated = !all_motion;
        u64 palette = 0;
        for (const auto& resource : vs.buffers) {
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || buffer.GetStride() != 16) continue;
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                gated = false;
                break;
            }
            const VAddr address = buffer.base_address;
            if (role == Motion::BufferRole::SmallSkeleton &&
                memory->IsValidGpuMapping(address, 0) &&
                memory->ClampRangeSize(address, size) == size) {
                palette = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                               palette);
            }
        }
        push_data.motion_param = 0;
        // The weapons in the hunter's hands have small palettes that read all zero here (the
        // GPU fills them later), so the gate alone calls them still for good. The RT scene
        // knows them as animated: a draw it saw animating in the last few frames skips the
        // gate. RtCaptureDraw notes it, so this is a frame late and needs the RT scene on.
        // BB_OBJECT_MOTION_RT_GATE=0: the gate alone.
        static const bool rt_gate = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_RT_GATE");
            return !value || value[0] != '0';
        }();
        bool moving = !gated;
        if (gated) {
            moving = object_motion->Moving({.shader = vs.pgm_hash,
                                            .geometry = motion_geometry,
                                            .indices = index_address,
                                            .index_count = regs.num_indices,
                                            .instances = regs.num_instances.NumInstances(),
                                            .first_instance = first_instance},
                                           palette);
            if (!moving && rt_gate && rt_cache) {
                const std::array<u64, 4> identity{vs.pgm_hash, motion_geometry, index_address,
                                                  regs.num_indices};
                motion_still = XXH3_64bits(identity.data(), sizeof(identity)) | 1;
                const auto seen = motion_animated.find(motion_still);
                moving = seen != motion_animated.end() &&
                         rt_cache->Frame() - seen->second <= MotionAnimatedFrames;
            }
        }
        if (moving) {
            Motion::VertexRange range{base_vertex, regs.num_indices};
            u64 topology = 0;
            if (is_indexed) {
                range = {};
                const u64 bytes = u64(regs.num_indices) * index_size;
                if (index_address && memory->IsValidGpuMapping(index_address, 0) &&
                    memory->ClampRangeSize(index_address, bytes) == bytes) {
                    const bool restart = regs.enable_primitive_restart != 0;
                    const u32 count = regs.num_indices;
                    const auto scanned = object_motion->IndexRange(
                        {index_address, count, index_size, s32(base_vertex), restart}, [&] {
                            const auto* data = reinterpret_cast<const void*>(index_address);
                            const auto scan_range =
                                index_size == 2
                                    ? Motion::IndexedRange(
                                          std::span(static_cast<const u16*>(data), count),
                                          s32(base_vertex), restart)
                                    : Motion::IndexedRange(
                                          std::span(static_cast<const u32*>(data), count),
                                          s32(base_vertex), restart);
                            return Motion::IndexRangeCache::Result{scan_range,
                                                                   XXH3_64bits(data, bytes)};
                        });
                    range = scanned.range;
                    topology = scanned.topology;
                }
            }
            push_data.motion_param = object_motion->PrepareDraw({
                .shader = vs.pgm_hash,
                .geometry = motion_geometry,
                .indices = index_address,
                .topology = topology,
                .index_count = regs.num_indices,
                .instances = regs.num_instances.NumInstances(),
                .first_instance = first_instance,
                .vertices = range,
            });
        }
    }
    if (rt_draw && rt_constants_valid && motion_geometry) {
        RtCaptureDraw(pipeline, index_offset);
    } else if (rt_draw) {
        NoteRtSkip(pipeline, !rt_constants_valid ? Rt::Skip::NoConstants : Rt::Skip::NoGeometry);
    }
    // bbport: sprite marks (Shader::ParticleLight). The particle shaders' variant reads the
    // draw's mode; 0 is a sprite drawn as the game draws it.
    bool hidden_texture = false;
    const auto* effect_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const bool texture_marks = rt_bounce && rt_bounce_done && !rt_second_view &&
                               rt_cache->Active() && BbSettings::Get().rt_path;
    if (rt_bounce && effect_ps && u32(effect_ps->pgm_hash) == RtBounce::OverlayPS) {
        // This layer uses its own vertex format. Never read it as a particle or apply
        // a texture mark to a non-additive pass that happens to share the shader.
        using Blend = AmdGpu::BlendControl;
        const auto& blend = capture_key.blend_controls[0];
        if (capture_key.particle_light) {
            push_data.motion_param = 0;
        }
        if (texture_marks && !regs.depth_control.depth_write_enable &&
            u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash) == RtBounce::OverlayVS &&
            blend.enable && blend.color_func == Blend::BlendFunc::Add &&
            blend.color_src_factor == Blend::BlendFactor::SrcAlpha &&
            blend.color_dst_factor == Blend::BlendFactor::One) {
            const auto overlay = SpriteTextureOf(pipeline, used_prepared, true);
            hidden_texture = rt_bounce->TextureHidden(overlay.key);
            if (capture_key.particle_light) {
                push_data.motion_param = rt_bounce->ParticleLightMode(overlay, false);
            }
        }
    } else if (capture_key.particle_light && effect_ps &&
               effect_ps->pgm_hash == RtCircularParticles::PixelShader) {
        // Only the matching indirect draw reads the sprite mode for this shader.
        push_data.motion_param = 0;
    } else if (capture_key.particle_light && rt_bounce) {
        const RtBounce::SpriteTexture sprite = SpriteTextureOf(pipeline, used_prepared);
        hidden_texture = texture_marks && rt_bounce->TextureHidden(sprite.key);
        const auto& blend = pipeline->GetGraphicsKey().blend_controls[0];
        const bool covers =
            blend.enable &&
            blend.color_dst_factor == AmdGpu::BlendControl::BlendFactor::OneMinusSrcAlpha;
        push_data.motion_param = rt_bounce->ParticleLightMode(sprite, covers);
        // A visibility mark skips the image only. Keep independent light, burst, wind and
        // mist hint observations working even if the artist hides the original texture.
        if (sprite.key != 0) {
            NoteSpritePositions(pipeline, regs, memory, *rt_bounce, sprite,
                                rt_bounce->WindSprite(sprite), rt_bounce->HintSprite(sprite));
        }
    }
    // bbport: a bullet's streak shows a shot's path through the fog, a miss's too.
    if (rt_bounce && rt_bounce->FogPhysicsActive()) {
        const u32 vs_hash = u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
        if (RtBounce::StreakVertexShader(vs_hash)) {
            NoteStreakDraw(pipeline, regs, memory, *rt_bounce,
                           SpriteTextureOf(pipeline, used_prepared).key);
        } else if (vs_hash == RtBounce::SparkVertexShader) {
            NoteSparkDraw(pipeline, regs, memory, *rt_bounce);
        }
    }
    // bbport: jitter geometry drawn with the scene depth, not full-screen passes (a shifted
    // full-screen quad leaves an edge column unwritten).
    draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
        draw_jitter = upscaler->Jitter();
    }
    SetProjectionJitter(push_data, regs, draw_jitter);
    pipeline->BindResources(set_writes, push_data);
    if (motion_draw)
        object_motion->BindParameters(pipeline->GetLayout());
    UpdateDynamicState(pipeline, is_indexed, full_water_color);
    StencilTrace(regs, pipeline);
#ifndef BB_PT_PUBLIC
    if (full_water_color && scheduler.WillBeginRendering(state)) {
        rt_bounce->PrepareWaterColorDraw();
    }
#endif
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    if (FrameCapture::Active() && pipeline->HasGameHandle()) {
        FrameCapture::Note(water_game_shader ? "\n  water draw: the game's own shader"
                                             : "\n  water draw: rt_water_surface.frag");
    }
    const u32 num_indices = regs.num_indices;
    const u32 num_instances = regs.num_instances.NumInstances();
    const u32 first_vertex = vertex_offset;
    const u32 first_instance = instance_offset;
    // See-through glass: the glass's draw is left out (unless it captures for the RT cache).
    // The game's ambient/lamp light draws are left out too when path tracing owns the lighting
    // (rt_skip_light_draw: their bindings ran above, so the lamp records were collected).
    const bool hidden =
        (rt_hide_draw && (push_data.motion_param >> Shader::RtCapture::ParamShift) == 0) ||
        rt_skip_light_draw || hidden_texture;
    if (rt_hide_draw) {
        ++rt_glass_counts[hidden ? 2 : 3];
    }
    rt_hide_draw = false;
    rt_skip_light_draw = false;
    if (!hidden) {
        vk::Pipeline handle = water_game_shader ? pipeline->GameHandle() : pipeline->Handle();
#ifndef BB_PT_PUBLIC
        if (water_color_handle) {
            handle = water_color_handle;
        }
#endif
        const auto* marked_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const u32 checkpoint = Checkpoints::Note("draw vs/ps/indices", vs_info.pgm_hash,
                                                 marked_ps ? marked_ps->pgm_hash : 0, num_indices);
        const bool capture = (push_data.motion_param >> Shader::RtCapture::ParamShift) != 0;
        const bool raster_off = regs.clipper_control.dx_rasterization_kill;
        const auto draw = [&](u32 first, u32 count, bool skip) {
            if (skip && !capture) {
                return;
            }
#ifndef BB_PT_PUBLIC
            if (full_water_color && !skip && !raster_off && count && num_indices &&
                FrameCapture::Active()) {
                FrameCapture::Note("\n  water draw: e3021062 full-precision color target active");
            }
#endif
            // A recapture needs the vertex shader even for hidden placements. Suppress their
            // colour and depth writes and restore the dynamic state before the next run.
            scheduler.Record([=](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                Checkpoints::Start(cmdbuf, checkpoint);
                if (skip && !raster_off) {
                    cmdbuf.setRasterizerDiscardEnable(true);
                }
                if (is_indexed) {
                    cmdbuf.drawIndexed(num_indices, count, 0, s32(first_vertex), first);
                } else {
                    cmdbuf.draw(num_indices, count, first_vertex, first);
                }
                if (skip && !raster_off) {
                    cmdbuf.setRasterizerDiscardEnable(false);
                }
                Checkpoints::Finish(cmdbuf, checkpoint);
            });
        };
        if (rt_hidden_instances.empty()) {
            draw(first_instance, num_instances, false);
        } else {
            Rt::ForEachMeshRun(rt_hidden_instances, first_instance, draw);
        }
    }
    if (FrameCapture::Active()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        // A BB_CAPTURE_DRAWS_VS draw (the light quads): its depth and stencil tests, and the
        // probed pixel of its light target after it.
        const bool per_draw = FrameCapture::PerDraw(vs_info.pgm_hash);
        std::string detail;
        if (per_draw) {
            const auto& dc = regs.depth_control;
            const auto& front = regs.stencil_ref_front;
            detail = std::format(": depth test {} func {} write {} bounds {}; stencil {} func {} "
                                 "ref {:02x} mask {:02x}{}",
                                 u32(dc.depth_enable), u32(dc.depth_func),
                                 u32(dc.depth_write_enable), u32(dc.depth_bounds_enable),
                                 u32(dc.stencil_enable), u32(dc.stencil_ref_func),
                                 u32(front.stencil_test_val), u32(front.stencil_mask),
                                 hidden ? "; left out (path tracing)" : "");
        }
        FrameCapture::Draw(vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices, num_instances,
                           detail);
        // The probed pixel after the draw: the light targets through the light quads, then the
        // picture through every later draw (BB_CAPTURE_DRAWS_VS set).
        const auto& probe = BbSettings::Get();
        if (cb_descs[0].first && probe.probe_u >= 0.0f && probe.probe_v >= 0.0f) {
            auto& image = texture_cache.GetImage(cb_descs[0].first);
            const bool light = per_draw &&
                               image.info.pixel_format == vk::Format::eB10G11R11UfloatPack32;
            const bool picture = image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat;
            if (light || picture) {
                const u32 width = image.info.size.width, height = image.info.size.height;
                const u32 x = std::min(u32(probe.probe_u * width), width - 1);
                const u32 y = std::min(u32(probe.probe_v * height), height - 1);
                if (const auto slot =
                        FrameCapture::NextPixel(instance, scheduler, image.info.guest_address, x,
                                                y, width, height, picture)) {
                    runtime.ReadPixel(&image, x, y, slot->buffer, slot->offset);
                }
            }
        }
        if (const auto& bc = regs.blend_control[0]; bc.enable && regs.color_buffers[0]) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  blend ps %08x idx %u: src %u dst %u func %u z %u%u",
                          u32(ps ? ps->pgm_hash : 0), num_indices, u32(bc.color_src_factor),
                          u32(bc.color_dst_factor), u32(bc.color_func),
                          u32(regs.depth_control.depth_enable),
                          u32(regs.depth_control.depth_write_enable));
            FrameCapture::Note(note);
        }
        // A draw of a UI pass, or one whose viewport does not fill its finished-frame target:
        // the viewport and the scale it is drawn with.
        if (cb_descs[0].first && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
            const auto& info = texture_cache.GetImage(cb_descs[0].first).info;
            const auto& vp = regs.viewports[0];
            const float w = std::abs(vp.xscale) * 2.0f, h = std::abs(vp.yscale) * 2.0f;
            const bool frame = (info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
                                info.pixel_format == vk::Format::eR8G8B8A8Srgb) &&
                               info.size.width == SceneResolution::Guest().width &&
                               info.size.height == SceneResolution::Guest().height;
            if (ui_pass.active || (frame && (std::abs(w - float(info.size.width)) >= 0.5f ||
                                             std::abs(h - float(info.size.height)) >= 0.5f))) {
                FrameCapture::Note(std::format(
                    "\n  view vs {:08x} ps {:08x} idx {}: viewport {:g}x{:g} at {:g},{:g}, clip off "
                    "{}, viewport transform {}{}, target {}x{}, drawn at x{:.3f} y{:.3f}, UI pass {}",
                    u32(vs_info.pgm_hash), u32(ps ? ps->pgm_hash : 0), num_indices, w, h,
                    vp.xoffset - std::abs(vp.xscale), vp.yoffset - std::abs(vp.yscale),
                    u32(regs.IsClipDisabled()), u32(regs.viewport_control.xscale_enable),
                    u32(regs.viewport_control.yscale_enable), info.size.width, info.size.height,
                    target_scale[0], target_scale[1], u32(ui_pass.active)).c_str());
            }
        }
        // Capture draws without a color image. Shadow passes keep color slot 0 with no image.
        // Slots past the key's MRT count are stale.
        const u32 slots = std::bit_width(pipeline->GetGraphicsKey().mrt_mask);
        if (db_desc.first && std::none_of(cb_descs.begin(), cb_descs.begin() + slots,
                                          [](const auto& d) { return bool(d.first); })) {
            ShadowResearchNote(pipeline, is_indexed, index_offset);
        }
        // The screen-space sun shadow mask (f55643de) and the AO merge into it (a291c498): their
        // constants (cascade matrices) and color write mask.
        if (ps && (u32(ps->pgm_hash) == 0xf55643de || u32(ps->pgm_hash) == 0xa291c498)) {
            std::string note = std::format("\n  mask ps {:08x} write mask {:08x}",
                                           u32(ps->pgm_hash), u32(regs.color_target_mask.raw));
            for (const auto& resource : ps->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*ps);
                const u32 size = buffer.GetSize();
                note += std::format("\n  mask-buffer size {} at {:#x}:", size, buffer.base_address);
                if (!memory->IsValidGpuMapping(buffer.base_address, 0) ||
                    memory->ClampRangeSize(buffer.base_address, size) != size) {
                    continue;
                }
                const auto* f = reinterpret_cast<const float*>(buffer.base_address);
                for (u32 i = 0; i < std::min(size / 4, 256u); ++i) {
                    if (i % 8 == 0) note += std::format("\n    [{:3}]", i);
                    note += std::format(" {:12.6g}", f[i]);
                }
            }
            FrameCapture::Note(note.c_str());
        }
    }
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    MaybeSubmitEarly();
    // bbport: like direct draws, handed to the recording thread after the pipeline selection.
    // Otherwise the GPU thread waits here for a whole frame of queued draws.
    const bool pipelined = UseDrawPipe() && FilterDrawPasses() &&
                           !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    const IndirectDraw indirect = {arg_address + offset, count_address, stride, max_count};
    if (pipelined) {
        PostDraw(pipeline, nullptr, is_indexed, 0, nullptr, &indirect);
        return;
    }
    DrawIndirectRecord(pipeline, is_indexed, indirect);
}

// bbport: RT geometry cache (docs/RT_SHADOWS.md, "Static G-buffer capture"). A static placement
// seen for the first time stores its clip positions this frame; known ones store nothing.
void Rasterizer::RtCaptureDraw(const GraphicsPipeline* pipeline, u32 index_offset) {
    const RtCpuScope cpu_total{RtCpuProfile::CaptureDraw};
    const auto& regs = Regs();
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    // Palettes of 3x4 world matrices (camera independent) tell placements of one mesh apart:
    // small ones for static world pieces, large ones for skinned characters and for instanced
    // props and vegetation. Size cannot tell static from animated, so every palette goes into
    // the key, and CachePolicy::Stable keeps out keys that change from frame to frame.
    u64 placement = 0;
    u32 largest_buffer = 0;
    // The largest readable palette, for the probe below that locates animated or unstable draws.
    const float* palette_data = nullptr;
    u32 palette_size = 0;
    VAddr palette_address = 0;
    for (const auto& resource : vs.buffers) {
        if (resource.IsSpecial()) continue;
        const auto buffer = resource.GetSharp(vs);
        if (!buffer.Valid() || buffer.GetStride() != 16) continue;
        const u32 size = buffer.GetSize();
        if (size != 864) {
            largest_buffer = std::max(largest_buffer, size);
        }
        const auto role = Motion::ClassifyBuffer(size);
        const bool palette = role != Motion::BufferRole::Other || size > 16384;
        const VAddr address = buffer.base_address;
        // Research log (docs/RT_SHADOWS.md, "Instanced props and vegetation"): shows whether
        // large palettes move with the camera or by themselves. Once every 120 frames per
        // vertex shader.
        if (BbPtLog::Detailed() && palette && size >= 640 && memory->IsValidGpuMapping(address, 0) &&
            memory->ClampRangeSize(address, 48) == 48) {
            static std::unordered_map<u64, u64> logged;
            u64& last = logged[vs.pgm_hash];
            if (rt_cache->Frame() >= last + 120) {
                last = rt_cache->Frame();
                const auto* m = reinterpret_cast<const float*>(address);
                std::printf("RT palette: frame %llu vs %08x size %u at %llx: row0 %.3f %.3f %.3f "
                            "%.3f row1 %.3f %.3f %.3f %.3f row2 %.3f %.3f %.3f %.3f; camera %.3f "
                            "%.3f %.3f\n",
                            (unsigned long long)rt_cache->Frame(), u32(vs.pgm_hash), size,
                            (unsigned long long)address, m[0], m[1], m[2], m[3], m[4], m[5], m[6],
                            m[7], m[8], m[9], m[10], m[11], rt_constants[183], rt_constants[187],
                            rt_constants[191]);
            }
        }
        if (palette && memory->IsValidGpuMapping(address, 0) &&
            memory->ClampRangeSize(address, size) == size) {
            const RtCpuScope cpu{RtCpuProfile::PaletteHash};
            placement = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                             placement);
            if (size >= 96 && size > palette_size) {
                palette_size = size;
                palette_data = reinterpret_cast<const float*>(address);
                palette_address = address;
            }
        }
    }
    const auto [base_vertex, first_instance] =
        GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
    const u32 index_size = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
    const u32 count = regs.num_indices;
    const u64 bytes = u64(count) * index_size;
    const u32 instances = regs.num_instances.NumInstances();
    // Instanced map batches (the per-instance placement shaders, RtInstancePlacements) carry
    // hundreds of instances and must be captured: a wall batch left out lets the sun through.
    // Other instanced draws (effects, crowds) keep the tight cap, since a 500-instance ember
    // batch would drown the dynamic budgets.
    const u32 vs_hash = u32(vs.pgm_hash);
    const bool map_batch = vs_hash == 0x6a833138u || vs_hash == 0x63220f67u ||
                           vs_hash == 0x9da6aacbu || vs_hash == 0x3eaa5555u;
    if (instances == 0 || instances > (map_batch ? 512u : 64u)) {
        NoteRtSkip(pipeline, Rt::Skip::Instances);
        return;
    }
    // Blended draws without a depth write are light, not matter (an additive god-ray cone, for
    // one). Captured, they would sit in the dynamic BLAS as opaque occluders. Blended draws
    // that write depth (decals, wet ground) still capture.
    if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
        !regs.depth_control.depth_write_enable) {
        NoteRtSkip(pipeline, Rt::Skip::Blended);
        return;
    }
    if (!index_address || !count || !memory->IsValidGpuMapping(index_address, 0) ||
        memory->ClampRangeSize(index_address, bytes) != bytes) {
        NoteRtSkip(pipeline, Rt::Skip::IndexMemory);
        return;
    }
    const bool restart = regs.enable_primitive_restart != 0;
    // Alpha-tested surfaces (leaf cards, grass) are kept apart: as opaque triangles they would
    // block rays with the transparent parts of their cards (TLAS mask 0x2, see RtAccel).
    const auto* fs = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    const bool discards = !rt_forward_pane_draw && fs && fs->has_discard;
    // DB_ALPHA_TO_MASK (context register 0xA2DC, bit 0): alpha to coverage, which on
    // single-sample targets is an alpha test without a discard.
    constexpr u32 DbAlphaToMask = 0xA2DC;
    const bool alpha_to_mask =
        !rt_forward_pane_draw && (regs.reg_array[DbAlphaToMask] & 1) != 0;
    const bool alpha_tested = discards || alpha_to_mask;
    const auto* data = reinterpret_cast<const void*>(index_address);
    std::optional<RtCpuScope> cpu_range{RtCpuProfile::IndexRange};
    const auto scanned = rt_cache->IndexRange(
        {index_address, count, index_size, s32(base_vertex), restart}, [&] {
            const auto range =
                index_size == 2
                    ? Motion::IndexedRange(std::span(static_cast<const u16*>(data), count),
                                           s32(base_vertex), restart)
                    : Motion::IndexedRange(std::span(static_cast<const u32*>(data), count),
                                           s32(base_vertex), restart);
            return Motion::IndexRangeCache::Result{range, XXH3_64bits(data, bytes)};
        });
    cpu_range.reset();
    if (!scanned.range.count) {
        NoteRtSkip(pipeline, Rt::Skip::EmptyRange);
        return;
    }
    if (discards) {
        NoteRtSkip(pipeline, Rt::Skip::AlphaTested);
        rt_alpha_shaders.Note(fs->pgm_hash,
                              fs->rt_alpha.valid ? Rt::Skip::AlphaTested : Rt::Skip::AlphaToMask,
                              u64(count / 3) * instances);
    }
    if (alpha_to_mask) {
        NoteRtSkip(pipeline, Rt::Skip::AlphaToMask);
    }
    RtNoteAlbedo(fs, u64(count / 3) * instances);
    // Instanced props and vegetation draw per-frame packed batches: each instance's placement is
    // the root matrix it reads (docs/RT_SHADOWS.md, "Palettes are per-frame packed lists").
    static thread_local std::vector<u64> instance_placements;
    static thread_local std::vector<std::array<float, 3>> instance_positions;
    {
        const RtCpuScope cpu{RtCpuProfile::Placements};
        RtInstancePlacements(pipeline, vs, instances, first_instance, scanned.range,
                             instance_placements, map_batch ? &instance_positions : nullptr);
    }
    const Rt::DrawKey draw_key{.shader = vs.pgm_hash,
                               .geometry = motion_geometry,
                               .indices = index_address,
                               .topology = scanned.topology,
                               .placement = placement,
                               .index_count = count,
                               .instances = instances,
                               .first_instance = first_instance,
                               .base_vertex = s32(base_vertex)};
    // Match the cache's exact placement keys before drawing. A shared index buffer alone
    // cannot distinguish two copies of a model or a neighbouring object in the same batch.
    if (rt_marks && rt_marks->HasHidden() && !rt_second_view && BbSettings::Get().rt_path) {
        const auto hidden = [&](const Rt::DrawKey& key) {
            const auto entry = rt_cache->Lookup(key);
            return entry && rt_marks->IsHidden(*entry);
        };
        if (instance_placements.empty()) {
            if (hidden(draw_key)) {
                rt_hidden_instances.assign(instances, 1);
            }
        } else if (instance_placements.size() == instances) {
            Rt::DrawKey key = draw_key;
            key.instances = 1;
            key.first_instance = 0;
            for (u32 i = 0; i < instances; ++i) {
                key.placement = instance_placements[i];
                if (hidden(key)) {
                    if (rt_hidden_instances.empty()) {
                        rt_hidden_instances.resize(instances);
                    }
                    rt_hidden_instances[i] = 1;
                }
            }
        }
    }
    // See-through glass: a glass mesh's draw is left out and never captured again. Packed
    // batches have an entry per instance (RtGeometryCache::PrepareDraw's mesh key: one
    // instance, its placement), so each placement is looked up. One glass placement hides the
    // whole draw.
    // The later pane draw can use this frame's marks directly. A reused cache slot
    // must not inherit the last pane's visibility from the previous frame.
    const auto& hidden_entries =
        rt_forward_pane_draw ? rt_accel->MarkedGlassEntries() : rt_hidden_entries;
    if (!hidden_entries.empty() &&
        (rt_forward_pane_draw ? rt_bounce_done && rt_see_through &&
                                   rt_hidden_generation == rt_cache->Generation()
                              : rt_hidden_meshes.contains(
                                    RtGlassMesh(vs.pgm_hash, index_address, count)))) {
        bool glass = false, missing = false;
        const auto check = [&](const Rt::DrawKey& key) {
            const auto entry = rt_cache->Lookup(key);
            if (!entry) {
                missing = true;
            } else if (*entry < hidden_entries.size() && hidden_entries[*entry]) {
                rt_cache->LeftOutDraw(*entry);
                glass = true;
            }
            // A placement not hidden yet (recaptured after its door moved) needs nothing here:
            // SetMarkedGlass runs every frame and re-admits it by its mesh.
        };
        if (instance_placements.empty()) {
            check(draw_key);
        } else {
            ++rt_glass_counts[4];
            Rt::DrawKey key = draw_key;
            key.instances = 1;
            key.first_instance = 0;
            for (const u64 instance_placement : instance_placements) {
                key.placement = instance_placement;
                check(key);
            }
        }
        if (glass) {
            // Not captured either: a new placement's capture would draw the whole batch.
            rt_hide_draw = true;
            ++rt_glass_counts[1];
            return;
        }
        if (missing) {
            ++rt_glass_counts[5];
        }
    }
    RtGeometryCache::DrawInfo::Alpha alpha_storage{};
    const auto* alpha = discards ? RtDrawAlpha(*fs, alpha_storage) : nullptr;
    RtGeometryCache::DrawInfo::Surface surface_storage{};
    // Alpha-tested draws take their colour at the alpha test's coordinates (RtGeometryCache).
    const auto* surface =
        fs && (!alpha_tested || alpha) ? RtDrawSurface(*fs, surface_storage) : nullptr;
    Rt::Skip outcome{};
    std::optional<RtCpuScope> cpu_prepare{RtCpuProfile::PrepareDraw};
    const u32 index = rt_cache->PrepareDraw({
        .key = draw_key,
        .constants = rt_forward_pane_draw ? rt_forward_pane_constants.data() : rt_constants.data(),
        .indices = data,
        .index_size = index_size,
        .restart = restart,
        .alpha_tested = alpha_tested,
        .largest_buffer = largest_buffer,
        .pixel_shader = fs ? fs->pgm_hash : 0,
        .cull = u32(Regs().polygon_control.cull_back) |
                (u32(Regs().polygon_control.cull_front) << 1) |
                (u32(Regs().polygon_control.front_face) << 2),
        .viewport = {Regs().viewports[0].xscale, Regs().viewports[0].yscale,
                     Regs().viewports[0].xoffset, Regs().viewports[0].yoffset},
        .viewport_depth = {Regs().viewports[0].zscale, Regs().viewports[0].zoffset,
                           Regs().viewport_depths[0].zmin, Regs().viewport_depths[0].zmax},
        .depth =std::bit_cast<u32>(Regs().depth_control),
        .stencil = std::bit_cast<u32>(Regs().stencil_ref_front),
        .poly_offset = {Regs().polygon_control.enable_polygon_offset_front
                            ? Regs().poly_offset.front_scale : 0.0f,
                        Regs().polygon_control.enable_polygon_offset_front
                            ? Regs().poly_offset.front_offset : 0.0f},
        .depth_image = db_desc.first ? db_desc.first.index : ~0u,
        .vertices = scanned.range,
        .instance_placements = instance_placements,
        .gpu_root = rt_gpu_root,
        .character_root = rt_character_root,
        .skin_bones = vs.rt_skin_bones,
        .alpha = alpha,
        .surface = surface,
        .marks = rt_marks.get(),
    }, outcome);
    cpu_prepare.reset();
    NoteRtSkip(pipeline, outcome);
    if (outcome == Rt::Skip::Dynamic || outcome == Rt::Skip::Unstable) {
        // By model, for ReportRtLiveTwins.
        const u32 ps = fs ? u32(fs->pgm_hash) : 0u;
        const u64 words[3] = {vs.pgm_hash, (u64(ps) << 32) | count,
                              (u64(scanned.range.count) << 32) | (u64(instances) << 1) |
                                  (outcome == Rt::Skip::Unstable ? 1u : 0u)};
        auto& row = rt_live_draws[XXH3_64bits(words, sizeof(words))];
        if (row.draws++ == 0) {
            const auto bytes = [&](u32 b) -> u32 {
                return vs.rt_batch.valid && b < vs.buffers.size() && !vs.buffers[b].IsSpecial() &&
                               vs.buffers[b].GetSharp(vs).Valid()
                           ? vs.buffers[b].GetSharp(vs).GetSize()
                           : 0;
            };
            row.vs = u32(vs.pgm_hash);
            row.ps = ps;
            row.index_count = count;
            row.vertices = scanned.range.count;
            row.instances = instances;
            row.unstable = outcome == Rt::Skip::Unstable;
            row.record_bytes = bytes(vs.rt_batch.record_buffer);
            row.matrix_bytes = bytes(vs.rt_batch.matrix_buffer);
            row.skin_bones = vs.rt_skin_bones;
            row.top_bone =
                vs.rt_batch.valid ? RtMaxBone(pipeline, vs, scanned.range) : std::nullopt;
        }
    }
    if (BbStats::enabled && (outcome == Rt::Skip::Dynamic || outcome == Rt::Skip::Unstable) &&
        pipeline->GetGraphicsKey().num_color_attachments >= 5) {
        auto& row = rt_motion_cover[(vs.pgm_hash & ~(3ull << 62)) |
                                    (outcome == Rt::Skip::Unstable ? 1ull << 63 : 0) |
                                    (alpha_tested ? 1ull << 62 : 0)];
        const u32 got = !motion_draw ? 0
                        : (push_data.motion_param & Shader::MotionVectors::ParamMask) ? 2 : 1;
        ++row.draws[got];
        row.triangles[got] += u64(count / 3) * instances;
    }
    if (outcome == Rt::Skip::Dynamic && motion_draw && motion_still) {
        const u64 frame = rt_cache->Frame();
        if (motion_animated.size() >= 4096) {
            std::erase_if(motion_animated, [&](const auto& seen) {
                return frame - seen.second > MotionAnimatedFrames;
            });
        }
        motion_animated[motion_still] = frame;
    }
    rt_accel->NoteDrawOfWatched(rt_cache->Frame(), u32(vs.pgm_hash), fs ? u32(fs->pgm_hash) : 0u,
                                count, scanned.range.count, instances, Rt::SkipName(outcome));
    // Diagnostic for map batches whose keys never finish a stability streak: logs which key
    // component changes between consecutive frames of the same draw, and where its instances
    // stand.
    if (BbPtLog::Detailed() && map_batch && outcome == Rt::Skip::Unstable) {
        struct RtLastKey {
            u64 frame = 0, geometry = 0, placement = 0;
            std::vector<u64> roots;
            u64 b1_address = 0;            ///< zero-palette draws: the palette slice
            std::vector<u32> b0, b3;       ///< zero-palette draws: model constants, buffer 3
        };
        static thread_local std::unordered_map<u64, RtLastKey> rt_last_keys;
        static thread_local u64 churn_window = 0, churn_prints = 0;
        const u64 now = rt_cache->Frame();
        auto& last = rt_last_keys[index_address];
        if (last.frame && now > last.frame && now - last.frame <= 4) {
            u32 changed = 0;
            const size_t common = std::min(last.roots.size(), instance_placements.size());
            for (size_t i = 0; i < common; ++i) {
                changed += last.roots[i] != instance_placements[i];
            }
            // Slot changes conflate the batch reordering with its membership changing; the
            // set difference tells them apart (a repacked batch reorders, entered = 0).
            u32 entered = 0;
            {
                const std::unordered_set<u64> last_set(last.roots.begin(), last.roots.end());
                for (const u64 p : instance_placements) {
                    entered += !last_set.contains(p);
                }
            }
            // A zero-palette draw (its root reads as the zero matrix) needs a stable per-copy
            // key, and the palette slice's address changes with the ring. This lists the
            // dwords of its model constants (buffer 0) and buffer 3 that change per frame.
            std::string detail;
            if (instance_positions.size() == 1 &&
                instance_positions[0] == std::array<float, 3>{}) {
                u64 b1_address = 0;
                std::vector<u32> b0, b3;
                for (u32 b = 0; b < 4 && b < vs.buffers.size(); ++b) {
                    if (vs.buffers[b].IsSpecial()) {
                        continue;
                    }
                    const auto sharp = vs.buffers[b].GetSharp(vs);
                    if (!sharp.Valid() || !memory->IsValidGpuMapping(sharp.base_address, 0) ||
                        memory->ClampRangeSize(sharp.base_address, sharp.GetSize()) !=
                            sharp.GetSize()) {
                        continue;
                    }
                    const u32* words = reinterpret_cast<const u32*>(sharp.base_address);
                    if (b == 0) {
                        b0.assign(words, words + sharp.GetSize() / 4);
                    } else if (b == 1) {
                        b1_address = sharp.base_address;
                    } else if (b == 3) {
                        b3.assign(words, words + sharp.GetSize() / 4);
                    }
                }
                char piece[64];
                if (b1_address != last.b1_address && last.b1_address) {
                    std::snprintf(piece, sizeof(piece), "; palette slice %llx -> %llx",
                                  (unsigned long long)last.b1_address,
                                  (unsigned long long)b1_address);
                    detail += piece;
                }
                const auto diff = [&](const char* name, const std::vector<u32>& now_words,
                                      const std::vector<u32>& before) {
                    if (before.empty() || before.size() != now_words.size()) {
                        return;
                    }
                    u32 total = 0;
                    std::string list;
                    for (size_t w = 0; w < now_words.size(); ++w) {
                        if (now_words[w] != before[w] && ++total <= 16) {
                            std::snprintf(piece, sizeof(piece), " %zu", w);
                            list += piece;
                        }
                    }
                    if (total) {
                        std::snprintf(piece, sizeof(piece), "; %s dwords changed %u:", name,
                                      total);
                        detail += piece;
                        detail += list;
                    }
                };
                diff("model", b0, last.b0);
                diff("b3", b3, last.b3);
                last.b1_address = b1_address;
                last.b0 = std::move(b0);
                last.b3 = std::move(b3);
            }
            if (now - churn_window >= 600) {
                churn_window = now;
                churn_prints = 0;
            }
            if (churn_prints < 12) {
                ++churn_prints;
                std::string roots;
                char buf[64];
                for (size_t i = 0; i < std::min<size_t>(instance_positions.size(), 6); ++i) {
                    std::snprintf(buf, sizeof(buf), " (%.1f %.1f %.1f)", instance_positions[i][0],
                                  instance_positions[i][1], instance_positions[i][2]);
                    roots += buf;
                }
                // The copies of a zero-palette mesh need another identity. The hashes show
                // whether the model constant buffer (buffer 0) and the palette's address are
                // stable per draw and distinct per copy.
                u64 model_hash = 0;
                u32 sizes[4] = {};
                for (u32 b = 0; b < 4 && b < vs.buffers.size(); ++b) {
                    if (vs.buffers[b].IsSpecial()) {
                        continue;
                    }
                    const auto sharp = vs.buffers[b].GetSharp(vs);
                    if (!sharp.Valid()) {
                        continue;
                    }
                    sizes[b] = sharp.GetSize();
                    if (b == 0 && memory->IsValidGpuMapping(sharp.base_address, 0) &&
                        memory->ClampRangeSize(sharp.base_address, sizes[0]) == sizes[0]) {
                        model_hash = XXH3_64bits(
                            reinterpret_cast<const void*>(sharp.base_address), sizes[0]);
                    }
                }
                std::printf("RT churn: frame %llu vs %08x indices %llx count %u x %u first %u: "
                            "placements %u of %zu changed, %u entered (%zu -> %zu), geometry %s, "
                            "palette %s at %llx, model %016llx, buffers %u/%u/%u/%u; roots%s\n",
                            (unsigned long long)now, vs_hash, (unsigned long long)index_address,
                            count, instances, first_instance, changed, common, entered,
                            last.roots.size(), instance_placements.size(),
                            last.geometry == motion_geometry ? "same" : "CHANGED",
                            last.placement == placement ? "same" : "CHANGED",
                            (unsigned long long)palette_address,
                            (unsigned long long)model_hash, sizes[0], sizes[1], sizes[2], sizes[3],
                            instance_placements.empty() ? " none (whole-draw key)" : roots.c_str());
                if (!detail.empty()) {
                    std::printf("RT churn:   %s\n", detail.c_str());
                }
            }
        }
        last.frame = now;
        last.geometry = motion_geometry;
        last.placement = placement;
        last.roots = instance_placements;
    }
    // Survey (BB_RT_DRAW_PROBES=1), once per 600 frames: every capture-path draw near the
    // camera with its shader, outcome and resolved roots, so the draw of an uncaptured mesh
    // can be found whatever shader draws it. Zero-palette draws (roots read as the origin)
    // are always listed.
    if (RtGeometryCache::DrawProbes() && rt_cache->Frame() % 600 == 90) {
        static thread_local u64 survey_frame = 0;
        static thread_local u32 survey_lines = 0;
        if (survey_frame != rt_cache->Frame()) {
            survey_frame = rt_cache->Frame();
            survey_lines = 0;
        }
        const float cam[3] = {rt_constants[183], rt_constants[187], rt_constants[191]};
        const auto near_camera = [&](float x, float y, float z) {
            return std::abs(x - cam[0]) < 15.0f && std::abs(y - cam[1]) < 15.0f &&
                   std::abs(z - cam[2]) < 15.0f;
        };
        bool close = false;
        if (map_batch) {
            for (const auto& p : instance_positions) {
                if (near_camera(p[0], p[1], p[2]) || (p[0] == 0 && p[1] == 0 && p[2] == 0)) {
                    close = true;
                    break;
                }
            }
        } else if (palette_data) {
            close = near_camera(palette_data[3], palette_data[7], palette_data[11]);
        }
        if (close && survey_lines < 80) {
            ++survey_lines;
            std::string roots;
            char buf[64];
            if (map_batch) {
                for (size_t i = 0; i < std::min<size_t>(instance_positions.size(), 8); ++i) {
                    std::snprintf(buf, sizeof(buf), " (%.1f %.1f %.1f)",
                                  instance_positions[i][0], instance_positions[i][1],
                                  instance_positions[i][2]);
                    roots += buf;
                }
            } else {
                std::snprintf(buf, sizeof(buf), " (%.1f %.1f %.1f)", palette_data[3],
                              palette_data[7], palette_data[11]);
                roots += buf;
            }
            std::printf("RT survey: frame %llu vs %08x ps %08x indices %llx count %u x %u "
                        "first %u: %s%s; roots%s\n",
                        (unsigned long long)rt_cache->Frame(), vs_hash,
                        fs ? u32(fs->pgm_hash) : 0u, (unsigned long long)index_address, count,
                        instances, first_instance, Rt::SkipName(outcome),
                        alpha_tested ? ", alpha-tested" : "", roots.c_str());
            // "Known" only says the key found an entry; the entry can still be out of the
            // TLAS (hidden, gone, dynamic, probation). Big meshes and zero-palette ones get
            // their entry's state printed.
            const bool zero_root = !instance_positions.empty() &&
                                   instance_positions[0] == std::array<float, 3>{};
            if (count >= 15000 || zero_root) {
                Rt::DrawKey k = draw_key;
                if (!instance_placements.empty()) {
                    k.instances = 1;
                    k.first_instance = 0;
                }
                const size_t parts = std::max<size_t>(
                    1, std::min<size_t>(instance_placements.size(), 2));
                for (size_t i = 0; i < parts; ++i) {
                    if (!instance_placements.empty()) {
                        k.placement = instance_placements[i];
                    }
                    if (const auto e = rt_cache->Lookup(k)) {
                        std::printf("RT survey:   %s\n", rt_cache->Describe(*e).c_str());
                    } else {
                        std::printf("RT survey:   part %zu: no entry\n", i);
                    }
                }
            }
        }
    }
    // Probe (BB_RT_DRAW_PROBES=1): every animated draw of one frame in 600, and the unstable
    // draws (never in the RT scene) of one frame in 120, with the translations of the first
    // two matrices of their largest palette (where the mesh is).
    if (RtGeometryCache::DrawProbes() &&
        ((outcome == Rt::Skip::Dynamic && rt_cache->Frame() % 600 == 450) ||
         (outcome == Rt::Skip::Unstable && rt_cache->Frame() % 120 == 30))) {
        const auto& vp = Regs().viewports[0];
        const float* m = palette_data;
        u32 buffer_sizes[6] = {};
        for (u32 b = 0; b < 6 && b < vs.buffers.size(); ++b) {
            if (!vs.buffers[b].IsSpecial() && vs.buffers[b].GetSharp(vs).Valid()) {
                buffer_sizes[b] = vs.buffers[b].GetSharp(vs).GetSize();
            }
        }
        std::printf("RT draw buffers: vs %08x sizes %u/%u/%u/%u/%u/%u\n", u32(vs.pgm_hash),
                    buffer_sizes[0], buffer_sizes[1], buffer_sizes[2], buffer_sizes[3],
                    buffer_sizes[4], buffer_sizes[5]);
        std::printf("RT %s draw: frame %llu vs %08x ps %08x %u vertices x %u from %u, %u "
                    "indices at %llx, param %u%s, viewport scale (%.0f %.0f) offset (%.0f %.0f), "
                    "camera %.3f %.3f %.3f, constants %08x, geometry %016llx placement "
                    "%016llx; first instance %u, palette %u bytes, matrix 0 at (%.2f %.2f %.2f), "
                    "matrix 1 at (%.2f %.2f %.2f)\n",
                    outcome == Rt::Skip::Dynamic ? "dynamic" : "unstable",
                    (unsigned long long)rt_cache->Frame(), u32(vs.pgm_hash),
                    fs ? u32(fs->pgm_hash) : 0u, scanned.range.count, instances,
                    scanned.range.first, count, (unsigned long long)index_address, index,
                    alpha_tested ? " alpha-tested" : "", vp.xscale, vp.yscale, vp.xoffset,
                    vp.yoffset, rt_constants[183], rt_constants[187], rt_constants[191],
                    u32(XXH3_64bits(rt_constants.data() + 180, 36 * sizeof(float))),
                    (unsigned long long)motion_geometry, (unsigned long long)placement,
                    first_instance, palette_size, m ? m[3] : 0.0f, m ? m[7] : 0.0f,
                    m ? m[11] : 0.0f, m ? m[15] : 0.0f, m ? m[19] : 0.0f, m ? m[23] : 0.0f);
    }
    push_data.motion_param |= index << Shader::RtCapture::ParamShift;
    const auto& key = pipeline->GetGraphicsKey();
    const auto& blend = key.blend_controls[0];
    using Blend = AmdGpu::BlendControl;
    if (key.pane_light && rt_forward_pane_draw && !motion_draw && !rt_hide_draw &&
        rt_bounce_done && rt_bounce && rt_bounce->ParticleLightReady() &&
        rt_marks &&
        blend.color_func == Blend::BlendFunc::Add &&
        blend.color_src_factor == Blend::BlendFactor::SrcAlpha &&
        blend.color_dst_factor == Blend::BlendFactor::OneMinusSrcAlpha) {
        // A packed draw shares one fragment mode. Every placement needs confirmed marks.
        const auto unmarked = [&](const Rt::DrawKey& placement_key) {
            const auto entry = rt_cache->Lookup(placement_key);
            const auto marks = entry ? rt_marks->CurrentEntryMarks(*entry) : std::nullopt;
            return marks && (*marks & (RtMeshMarks::Glass | RtMeshMarks::TintedWindow)) == 0;
        };
        const bool relight = instance_placements.empty()
            ? unmarked(draw_key)
            : std::ranges::all_of(instance_placements, [&](u64 instance_placement) {
                  Rt::DrawKey placement_key = draw_key;
                  placement_key.instances = 1;
                  placement_key.first_instance = 0;
                  placement_key.placement = instance_placement;
                  return unmarked(placement_key);
              });
        if (relight) {
            push_data.motion_param |= Shader::ParticleLight::ModeRelit;
        }
    }
}

// The RT alpha test of an alpha-tested draw (docs/RT_SHADOWS.md, "Foliage that lets light
// through"): Info::rt_alpha with this draw's values. Pixel shader inputs map to vertex shader
// outputs through the PS input control registers. Constants are read from guest memory, never
// from the constant ring.
const RtGeometryCache::DrawInfo::Alpha* Rasterizer::RtDrawAlpha(
    const Shader::Info& fs, RtGeometryCache::DrawInfo::Alpha& out) {
    const auto& test = fs.rt_alpha;
    if (!rt_alpha || !rt_alpha->Enabled() || !test.valid || test.uv[0].param != test.uv[1].param ||
        test.image >= fs.images.size()) {
        return nullptr;
    }
    using Test = Shader::InfoPersistent::RtAlphaTest;
    bool ok = true;
    const auto value = [&](const Test::Term& term) -> float {
        if (term.buffer == Test::None) {
            return term.value;
        }
        if (term.buffer >= fs.buffers.size() || fs.buffers[term.buffer].IsSpecial()) {
            ok = false;
            return 0.0f;
        }
        const auto sharp = fs.buffers[term.buffer].GetSharp(fs);
        const VAddr address = sharp.base_address + u64(term.dword) * 4;
        if (!sharp.Valid() || u64(term.dword) * 4 + 4 > sharp.GetSize() ||
            !memory->IsValidGpuMapping(address, 0) || memory->ClampRangeSize(address, 4) != 4) {
            ok = false;
            return 0.0f;
        }
        return *reinterpret_cast<const float*>(address);
    };
    const auto& regs = Regs();
    const auto output = [&](u8 ps_input) -> u32 {
        if (ps_input >= regs.num_interp || regs.ps_inputs[ps_input].use_default) {
            ok = false;
            return Shader::RtCapture::AttributeNone;
        }
        return regs.ps_inputs[ps_input].input_offset;
    };
    const bool has_factor = test.factor_param != Test::None;
    const u32 coords = output(test.uv[0].param);
    const u32 factor = has_factor ? output(test.factor_param) : Shader::RtCapture::AttributeNone;
    out.outputs = coords | factor << 8;
    out.select = u32(test.uv[0].comp & 3) | u32(test.uv[1].comp & 3) << 2 |
                 u32(test.factor_comp & 3) << 4 | (has_factor ? 64u : 0u);
    out.uv_transform = {value(test.uv[0].scale), value(test.uv[0].offset), value(test.uv[1].scale),
                        value(test.uv[1].offset)};
    out.threshold = value(test.threshold);
    if (!ok) {
        return nullptr;
    }
    const auto& image = fs.images[test.image];
    const auto layer = rt_alpha->Request(image.GetSharp(fs), image);
    if (!layer) {
        return nullptr;
    }
    out.layer = *layer;
    return &out;
}

// Textures at ray hits: Info::rt_albedo
// with this draw's values, as in RtDrawAlpha. The coordinates' pixel shader input is mapped to
// its vertex shader output, the tint is read from guest memory, and the texture gets its layer
// in the RT albedo array.
const RtGeometryCache::DrawInfo::Surface* Rasterizer::RtDrawSurface(
    const Shader::Info& fs, RtGeometryCache::DrawInfo::Surface& out) {
    const auto& albedo = fs.rt_albedo;
    const auto& program = fs.rt_program;
    if (!rt_albedo_tex || !rt_albedo_tex->Enabled() || (!albedo.valid && !program.valid)) {
        return nullptr;
    }
    using Test = Shader::InfoPersistent::RtAlphaTest;
    bool ok = true;
    const auto value = [&](const Test::Term& term) -> float {
        if (term.buffer == Test::None) {
            return term.value;
        }
        if (term.buffer >= fs.buffers.size() || fs.buffers[term.buffer].IsSpecial()) {
            ok = false;
            return 0.0f;
        }
        const auto sharp = fs.buffers[term.buffer].GetSharp(fs);
        const VAddr address = sharp.base_address + u64(term.dword) * 4;
        if (!sharp.Valid() || u64(term.dword) * 4 + 4 > sharp.GetSize() ||
            !memory->IsValidGpuMapping(address, 0) || memory->ClampRangeSize(address, 4) != 4) {
            ok = false;
            return 0.0f;
        }
        return *reinterpret_cast<const float*>(address);
    };
    const auto& regs = Regs();
    if (!albedo.valid) {
        // The albedo as a program (characters): the vertex outputs of its inputs, its constants
        // read now, and the layers of its textures.
        using Program = Shader::InfoPersistent::RtAlbedoProgram;
        static_assert(Program::MaxOps == RtGeometryCache::ProgramOps);
        std::array<u32, Program::MaxInputs> outputs{};
        for (u32 s = 0; s < Program::MaxInputs; ++s) {
            const u8 p = program.params[s];
            if (p == Test::None) {
                if (s == 0) {
                    return nullptr;
                }
                outputs[s] = Shader::RtCapture::AttributeNone;
                continue;
            }
            if (p >= regs.num_interp || regs.ps_inputs[p].use_default) {
                return nullptr;
            }
            outputs[s] = regs.ps_inputs[p].input_offset;
        }
        out.outputs = outputs[0] | outputs[1] << 8;
        out.extra_outputs = outputs[2] | outputs[3] << 8;
        out.select = 0;
        out.uv_transform = {1.0f, 0.0f, 1.0f, 0.0f};
        for (u32 i = 0; i < program.count; ++i) {
            const auto& op = program.ops[i];
            out.program_words[2 * i] = u32(op.code) | u32(op.a) << 8 | u32(op.b) << 16 |
                                       u32(op.c) << 24;
            out.program_words[2 * i + 1] =
                op.code == Program::Const ? std::bit_cast<u32>(value(op.term)) : 0u;
        }
        if (!ok) {
            return nullptr;
        }
        u32 layers = 0;
        for (u32 s = 0; s < Program::MaxTextures; ++s) {
            if (program.images[s] == Test::None) {
                continue;
            }
            if (program.images[s] >= fs.images.size()) {
                return nullptr;
            }
            const auto& image = fs.images[program.images[s]];
            const auto layer = rt_albedo_tex->Request(image.GetSharp(fs), image);
            if (!layer) {
                return nullptr;
            }
            layers |= (*layer & 0xffu) << (8 * s);
        }
        out.program = true;
        out.program_info = u32(program.count) | u32(program.outputs[0]) << 8 |
                           u32(program.outputs[1]) << 16 | u32(program.outputs[2]) << 24;
        out.program_layers = layers;
        out.layer = 0;
        out.tint = {1.0f, 1.0f, 1.0f};
        out.overlay = 0.0f;
        out.overlay_layer = ~0u;
        return &out;
    }
    if (albedo.uv[0].param != albedo.uv[1].param || albedo.image >= fs.images.size()) {
        return nullptr;
    }
    const u8 param = albedo.uv[0].param;
    if (param >= regs.num_interp || regs.ps_inputs[param].use_default) {
        return nullptr;
    }
    out.outputs = u32(regs.ps_inputs[param].input_offset) |
                  u32(Shader::RtCapture::AttributeNone) << 8;
    out.select = u32(albedo.uv[0].comp & 3) | u32(albedo.uv[1].comp & 3) << 2;
    out.uv_transform = {value(albedo.uv[0].scale), value(albedo.uv[0].offset),
                        value(albedo.uv[1].scale), value(albedo.uv[1].offset)};
    // The array holds the texture's rgb in order: other channel orders are not reproduced.
    if (albedo.channel[0] != 0 || albedo.channel[1] != 1 || albedo.channel[2] != 2) {
        return nullptr;
    }
    out.tint = {value(albedo.tint[0]), value(albedo.tint[1]), value(albedo.tint[2])};
    out.overlay = value(albedo.overlay);
    if (!ok) {
        return nullptr;
    }
    const auto& image = fs.images[albedo.image];
    const auto layer = rt_albedo_tex->Request(image.GetSharp(fs), image);
    if (!layer) {
        return nullptr;
    }
    out.layer = *layer;
    // The blended layer is taken when it shows (weight not 0) and its coordinates are other
    // components of the same output, unscaled (param3.zw, for one).
    out.overlay_layer = ~0u;
    const auto& lu = albedo.overlay_uv[0];
    const auto& lv = albedo.overlay_uv[1];
    const auto plain = [](const Test::Coord& c) {
        return c.scale.buffer == Test::None && c.scale.value == 1.0f &&
               c.offset.buffer == Test::None && c.offset.value == 0.0f;
    };
    if (out.overlay != 0.0f && albedo.overlay_image < fs.images.size() && lu.param == param &&
        lv.param == param && plain(lu) && plain(lv)) {
        const auto& layer_image = fs.images[albedo.overlay_image];
        if (const auto overlay = rt_albedo_tex->Request(layer_image.GetSharp(fs), layer_image)) {
            out.overlay_layer = *overlay;
            out.overlay_select = u32(lu.comp & 3) | u32(lv.comp & 3) << 2;
        }
    }
    return &out;
}

// The G-buffer's own targets: the normal (0) is R8G8B8A8Unorm and the albedo (2) R8G8B8A8Srgb,
// the formats RtBounce and the RR guides read them in.
bool Rasterizer::RtGBufferTargetsFit() {
    return cb_descs[0].first && cb_descs[2].first &&
           texture_cache.GetImage(cb_descs[0].first).info.pixel_format ==
               vk::Format::eR8G8B8A8Unorm &&
           texture_cache.GetImage(cb_descs[2].first).info.pixel_format ==
               vk::Format::eR8G8B8A8Srgb;
}

// The highest bone index a rigid mesh's vertices use (attribute 1 .w, unsigned), read once per
// vertex stream and range. Nullopt: no such attribute or an unexpected format.
std::optional<u32> Rasterizer::RtMaxBone(const GraphicsPipeline* pipeline, const Shader::Info& vs,
                                         Motion::VertexRange range) {
    const auto& fetch = pipeline->GetFetchShader();
    if (!fetch || !range.count) {
        return std::nullopt;
    }
    const auto attribute = std::ranges::find_if(fetch->attributes, [](const auto& a) {
        return a.semantic == 1 && a.GetStepRate() == Shader::Gcn::VertexAttribute::None;
    });
    if (attribute == fetch->attributes.end() || attribute->num_elements < 4) {
        return std::nullopt;
    }
    const auto sharp = attribute->GetSharp(vs);
    const u32 stride = sharp.GetStride();
    u32 component = 0, width = 0;
    switch (sharp.GetDataFmt()) {
    case AmdGpu::DataFormat::Format8_8_8_8:
        component = 3, width = 1;
        break;
    case AmdGpu::DataFormat::Format16_16_16_16:
        component = 6, width = 2;
        break;
    case AmdGpu::DataFormat::Format32_32_32_32:
        component = 12, width = 4;
        break;
    default:
        return std::nullopt;
    }
    if (sharp.GetNumberFmt() != AmdGpu::NumberFormat::Uint || !stride || stride < component + width) {
        return std::nullopt;
    }
    // A load reuses the memory for other meshes, and a stale answer would key the new mesh's
    // placements by too few matrices, so that copies share a key. The table is dropped on a
    // load. The key also carries a few bone values of the content, against reuse within one
    // load (LOD reloads).
    const u32 loads = __atomic_load_n(&runtime_map_loads, __ATOMIC_ACQUIRE);
    if (loads != rt_max_bones_load) {
        rt_max_bones.clear();
        rt_max_bones_load = loads;
    }
    const VAddr first = sharp.base_address + u64(range.first) * stride + component;
    const u64 bytes = u64(range.count - 1) * stride + width;
    // Unmapped content is not cached: the first draws of a streaming area would pin a wrong
    // answer for the mesh's whole stay.
    if (!memory->IsValidGpuMapping(first, 0) || memory->ClampRangeSize(first, bytes) != bytes) {
        return std::nullopt;
    }
    const auto* data = reinterpret_cast<const u8*>(first);
    const auto bone_at = [&](u32 v) -> u32 {
        const u8* p = data + u64(v) * stride;
        return width == 1 ? *p
               : width == 2 ? *reinterpret_cast<const u16*>(p)
                            : *reinterpret_cast<const u32*>(p);
    };
    const u64 content = u64(bone_at(0)) ^ (u64(bone_at(range.count / 2)) << 16) ^
                        (u64(bone_at(range.count - 1)) << 32);
    const u64 key = XXH3_64bits_withSeed(&range, sizeof(range), sharp.base_address ^
                                                                    (u64(stride) << 48) ^ width ^
                                                                    content);
    if (const auto it = rt_max_bones.find(key); it != rt_max_bones.end()) {
        return it->second;
    }
    std::optional<u32> top;
    u32 highest = 0;
    for (u32 v = 0; v < range.count; ++v) {
        highest = std::max(highest, bone_at(v));
    }
    // A rigid piece has a few bones; more is not a palette index (left to the root key).
    if (highest < 64) {
        top = highest;
    }
    if (rt_max_bones.size() > (1u << 16)) {
        rt_max_bones.clear();
    }
    rt_max_bones.emplace(key, top);
    return top;
}

// Hashes the root matrix (first 3x4 bone) of each placement.
// Palettes are per-frame packed lists shared by many draws, so a hash of a whole palette changes
// every frame and mixes in other objects (docs/RT_SHADOWS.md, "Palettes are per-frame packed
// lists"):
// - instanced (6a833138, 63220f67): buffer 1 holds a 13-vec4 record per instance; float 5 of it
//   is the instance's bone base (integer bits) into the 3-vec4 matrices of buffer 2;
// - one object per draw (9da6aacb, c829ee58, 3eaa5555, ...): float 20 of the 416-byte model
//   constants (buffer 0) is the bone base into the draw's palette buffer.
// `out` stays empty when the layout does not fit; the draw is then keyed by its whole palette.
void Rasterizer::RtInstancePlacements(const GraphicsPipeline* pipeline, const Shader::Info& vs,
                                      u32 instances, u32 first_instance, Motion::VertexRange range,
                                      std::vector<u64>& out,
                                      std::vector<std::array<float, 3>>* positions) {
    out.clear();
    rt_gpu_root = 0;
    rt_character_root = 0;
    if (positions) {
        positions->clear();
    }
    const auto read = [&](u32 buffer_index, u64 offset, u64 size) -> const u8* {
        if (buffer_index >= vs.buffers.size() || vs.buffers[buffer_index].IsSpecial()) {
            return nullptr;
        }
        const auto sharp = vs.buffers[buffer_index].GetSharp(vs);
        if (!sharp.Valid() || offset + size > sharp.GetSize()) {
            return nullptr;
        }
        const VAddr address = sharp.base_address + offset;
        if (!memory->IsValidGpuMapping(address, 0) ||
            memory->ClampRangeSize(address, size) != size) {
            return nullptr;
        }
        return reinterpret_cast<const u8*>(address);
    };
    const auto matrix = [&](u32 buffer_index, u32 bone) -> std::optional<u64> {
        const u8* data = read(buffer_index, u64(bone) * 48, 48);
        return data ? std::optional<u64>(XXH3_64bits(data, 48)) : std::nullopt;
    };
    // The root matrix's translation (where the instance stands), for the churn probe.
    const auto translation = [&](u32 buffer_index, u32 bone) {
        if (!positions) {
            return;
        }
        std::array<float, 3> at{};
        if (const u8* data = read(buffer_index, u64(bone) * 48, 48)) {
            const float* f = reinterpret_cast<const float*>(data);
            at = {f[3], f[7], f[11]};
        }
        positions->push_back(at);
    };
    // One object per draw: its vertices pick their bone (world = palette[base + bone] * pos,
    // bone = attribute 1 .w), and a map piece's vertices can use more than the root. Copies of
    // a piece with the same root matrix and other bones elsewhere must not share a key, so the
    // matrices base..base + the mesh's highest bone (RtMaxBone) are hashed: exactly what the
    // draw reads, nothing of its neighbours in the packed palette. BB_RT_ROOT_ONLY=1: the root
    // matrix alone.
    static const bool root_only = [] {
        const char* env = std::getenv("BB_RT_ROOT_ONLY");
        return env && std::atoi(env) != 0;
    }();
    const auto bones = [&](u32 buffer_index, u32 base) -> std::optional<u64> {
        const auto top = root_only ? std::nullopt : RtMaxBone(pipeline, vs, range);
        if (!top || *top == 0) {
            return matrix(buffer_index, base);
        }
        const u8* data = read(buffer_index, u64(base) * 48, u64(*top + 1) * 48);
        if (!data) {
            ++rt_bone_counts[1]; // beyond the buffer: the root alone
            return matrix(buffer_index, base);
        }
        ++rt_bone_counts[0];
        return XXH3_64bits(data, size_t(*top + 1) * 48);
    };
    const u32 shader = u32(vs.pgm_hash);
    if (shader == 0x3eaa5555u && instances == 1) {
        // Model constants and palette as for the generic case, but the palette is buffer 3.
        const u8* model = read(0, 20 * 4, 4);
        // Root only: buffer 3 is a slice of one big per-frame palette (neighbours change).
        const auto root = model ? matrix(3, *reinterpret_cast<const u32*>(model)) : std::nullopt;
        if (root) {
            out.push_back(*root);
            translation(3, *reinterpret_cast<const u32*>(model));
        }
        return;
    }
    // An instanced map batch: RtBatchPlacementPass reads the record and matrix buffers from
    // the shader's own IR, so adding a batch shader is one hash in `proven_batch` below.
    // A batch shader can also draw non-batch objects: characters and physics props bind a
    // 416-byte model block where the record buffer would be, and its dwords can misread as
    // records (dword 20 is the real root bone, dword 72 is whatever the block holds). Such a
    // draw must not be captured as static scenery or given per-instance placements, so the
    // record layout is taken only when the binding cannot be a model block:
    //  - a real record array: room for three or more records, which a 416-byte model block
    //    never has; or
    //  - a tight per-draw matrix slice: the matrix buffer holds exactly one 48-byte matrix
    //    per instance, where a character's palette is thousands of bytes whatever the
    //    instance count.
    // Everything else falls through: x1 draws to the generic path (the palette filters reject
    // the props; they are condemned and traced as dynamic when drawn), x2+ draws to the crowd
    // path (condemned and traced as dynamic, like characters).
    const auto buffer_bytes = [&](u32 b) -> u32 {
        return b < vs.buffers.size() && !vs.buffers[b].IsSpecial() &&
                       vs.buffers[b].GetSharp(vs).Valid()
                   ? vs.buffers[b].GetSharp(vs).GetSize()
                   : 0;
    };
    // The IR shape alone cannot admit a shader to static capture: instanced crowds carry
    // records and matrices exactly like a map batch, and while they idle their roots are
    // constant. Only matrices that never animate make a batch, and no buffer size shows that,
    // so admission stays with the shaders known to draw static scenery. The pass's detection
    // replaces the layout knowledge, not the list; its "RT batch:" log is the shortlist of
    // candidates for the list.
    const bool proven_batch =
        shader == 0x6a833138u || shader == 0x63220f67u || shader == 0xecbef4c7u;
    const u32 record_bytes = vs.rt_batch.valid ? buffer_bytes(vs.rt_batch.record_buffer) : 0;
    const bool record_array =
        vs.rt_batch.valid && record_bytes >= 3 * vs.rt_batch.record_stride;
    const bool matrix_slice = vs.rt_batch.valid && instances >= 2 &&
                              buffer_bytes(vs.rt_batch.matrix_buffer) == instances * 48;
    // A tight per-draw batch: the draw's own records (instances x stride; a pair's 416 bytes
    // are the size of a model block, which record_array cannot tell apart) over a small
    // matrix buffer of at most MaxBatchBones matrices per instance (a lantern's post, arm and
    // cage; a character's palette is thousands of bytes). Without this rule lanterns drawn a
    // few at a time fall to the crowd path: never captured, their lamps shine unblocked and
    // the meshes end up condemned as animated. Whatever is drawn this way and really moves is
    // still caught by the re-checks.
    constexpr u32 MaxBatchBones = 16;
    const u32 matrix_bytes = vs.rt_batch.valid ? buffer_bytes(vs.rt_batch.matrix_buffer) : 0;
    // At least the draw's records: three lanterns can be drawn from a four-record buffer.
    const bool tight_batch = vs.rt_batch.valid && instances >= 2 &&
                             record_bytes >= instances * vs.rt_batch.record_stride &&
                             matrix_bytes >= instances * 48 &&
                             matrix_bytes <= instances * MaxBatchBones * 48;
    // A tight batch is admitted whatever the shader; the proven shaders' bigger shapes stay
    // theirs. One shader can draw both crowds (palettes of thousands of bytes, kept out by the
    // matrix bound) and street lanterns four at a time (a handful of matrices each). Captured,
    // a lantern keeps its cached copy while off screen; traced live only, its housing goes
    // with the game's culling and its lamp shines unblocked. A captured mesh that moves is
    // condemned by the re-checks.
    // The Research Hall's props (book piles, hanging cloths: 4efb29f6, prop materials only) are
    // drawn two or three at a time over a pooled palette of 64 or 128 matrices, past the tight
    // bound. Traced live, such a prop would stand beside the cached copy of its lone draws:
    // two copies in the scene, the live one without the mesh marks. These batches are keyed
    // by the root alone, as the tight batches are.
    const bool prop_batch = shader == 0x4efb29f6u && vs.rt_batch.valid && instances >= 2 &&
                            record_bytes >= instances * vs.rt_batch.record_stride &&
                            matrix_bytes >= instances * 48;
    // A rigid batch, whatever its shader and however large the pooled palette: each vertex
    // stands on one matrix (furniture with a part per bone), so the matrices from the
    // instance's base to the mesh's highest bone are its whole pose, and their hash is its
    // placement. Limbs that move change those matrices every frame, so such a mesh never
    // becomes stable and stays traced live. BB_RT_RIGID_BATCH=0: off.
    static const bool rigid_batches = [] {
        const char* env = std::getenv("BB_RT_RIGID_BATCH");
        return !env || std::atoi(env) != 0;
    }();
    const bool listed_batch = (proven_batch && (record_array || matrix_slice)) || tight_batch ||
                              prop_batch;
    const auto top_bone = rigid_batches && !listed_batch && vs.rt_batch.valid && instances >= 2 &&
                                  vs.rt_skin_bones < 2
                              ? RtMaxBone(pipeline, vs, range)
                              : std::nullopt;
    const bool rigid_batch = top_bone &&
                             record_bytes >= instances * vs.rt_batch.record_stride &&
                             matrix_bytes >= (instances + *top_bone) * 48;
    if (rigid_batch) {
        static thread_local std::unordered_set<u64> logged_rigid;
        const u64 sig = (u64(shader) << 32) ^ (u64(instances) << 24) ^ (u64(*top_bone) << 16) ^
                        (u64(record_bytes) << 4) ^ matrix_bytes;
        if (logged_rigid.size() < 64 && logged_rigid.insert(sig).second) {
            std::printf("RT capture: rigid map batch admitted: vs %08x x %u, highest bone %u, "
                        "records %u bytes, matrices %u bytes\n",
                        shader, instances, *top_bone, record_bytes, matrix_bytes);
        }
    }
    if (tight_batch && !(proven_batch && (record_array || matrix_slice))) {
        static thread_local std::unordered_set<u64> logged_tight;
        const u64 sig = (u64(shader) << 32) ^ (u64(instances) << 20) ^ (u64(record_bytes) << 8) ^
                        matrix_bytes;
        if (logged_tight.size() < 32 && logged_tight.insert(sig).second) {
            std::printf("RT capture: tight map batch admitted: vs %08x x %u, records %u bytes, "
                        "matrices %u bytes\n",
                        shader, instances, record_bytes, matrix_bytes);
        }
    }
    if (listed_batch || rigid_batch) {
        // Records are indexed by the global instance id: a batch drawn with a first instance
        // reads records first_instance + i. A record buffer already offset to the draw's own
        // records (the probe read fails) falls back to indexing from 0.
        const auto& batch = vs.rt_batch;
        const auto record_at = [&](u64 id) {
            return read(batch.record_buffer, id * batch.record_stride + batch.record_offset, 4);
        };
        const u64 base = first_instance != 0 && record_at(first_instance) ? first_instance : 0;
        // A batch drawn with a first instance past the record buffer gets records 0.. from the
        // fallback, which are other instances' placements, and aliases their entries. Every
        // distinct (first, count, buffer) is logged once to show such a case.
        if (first_instance != 0) {
            const u32 records =
                vs.buffers.size() > batch.record_buffer &&
                        !vs.buffers[batch.record_buffer].IsSpecial() &&
                        vs.buffers[batch.record_buffer].GetSharp(vs).Valid()
                    ? vs.buffers[batch.record_buffer].GetSharp(vs).GetSize()
                    : 0;
            static thread_local std::unordered_set<u64> logged_firsts;
            const u64 sig = (u64(first_instance) << 40) ^ (u64(instances) << 20) ^ records;
            if (logged_firsts.size() < 64 && logged_firsts.insert(sig).second) {
                std::printf("RT capture: map batch first %u x %u, record buffer %u bytes "
                            "(%u records): %s\n",
                            first_instance, instances, records,
                            batch.record_stride ? records / batch.record_stride : 0,
                            base ? "global ids" : "FALLBACK to record 0");
            }
        }
        for (u32 i = 0; i < instances; ++i) {
            const u8* record = record_at(base + i);
            std::optional<u64> root;
            if (record) {
                const u32 base_bone = *reinterpret_cast<const u32*>(record);
                root = rigid_batch ? bones(batch.matrix_buffer, base_bone)
                                   : matrix(batch.matrix_buffer, base_bone);
            }
            if (!root) {
                out.clear();
                if (positions) {
                    positions->clear();
                }
                break;
            }
            out.push_back(*root);
            translation(batch.matrix_buffer, *reinterpret_cast<const u32*>(record));
        }
        if (out.empty() && instances > 1) {
            static u64 logged = 0;
            if (logged++ % 600 == 0) {
                std::printf("RT capture: map batch without instance placements: vs %08x, %u "
                            "instances, first %u (whole-draw key, likely never stable)\n",
                            shader, instances, first_instance);
            }
        }
        return;
    }
    if (instances != 1) {
        return;
    }
    if (shader == 0xc77a0097u || shader == 0xadf9e624u) {
        // Skinned roof pieces: the VS IR reads the root bone from buffer 2 dword 20 and the
        // palette from buffer 3, which the generic model-block search below does not find.
        // A buffer-3 root reading as zeros takes the address key, as the zero-palette draws
        // below do.
        const u8* model = read(2, 20 * 4, 4);
        if (!model) {
            return;
        }
        const u32 base = *reinterpret_cast<const u32*>(model);
        const u8* root_matrix = read(3, u64(base) * 48, 48);
        if (!root_matrix) {
            return;
        }
        if (std::all_of(root_matrix, root_matrix + 48, [](u8 byte) { return byte == 0; })) {
            const u64 address = vs.buffers[3].GetSharp(vs).base_address + u64(base) * 48;
            out.push_back(XXH3_64bits(&address, sizeof(address)));
            rt_character_root = address; // not rt_gpu_root: see rt_character_root
            if (positions) {
                positions->push_back({});
            }
            return;
        }
        if (const auto root = bones(3, base)) {
            out.push_back(*root);
            translation(3, base);
        }
        return;
    }
    // The model constants (dword 20: the root bone index) are usually buffer 0, but some
    // shaders bind them elsewhere. The first 416-byte buffer is the model block, wherever
    // it is bound.
    u32 model_buffer = ~0u;
    for (u32 b = 0; b < vs.buffers.size() && b < 4; ++b) {
        if (vs.buffers[b].IsSpecial()) {
            continue;
        }
        const auto sharp = vs.buffers[b].GetSharp(vs);
        if (sharp.Valid() && sharp.GetSize() == 416) {
            model_buffer = b;
            break;
        }
    }
    if (model_buffer == ~0u) {
        return;
    }
    // The palette is one of the draw's palette-like buffers (3x4 matrices, stride 16). A draw
    // can bind two: a small one holding the real matrices and a larger one reading as zeros
    // at record time, so the size filters alone are ambiguous. The candidate whose root
    // matrix holds a transform wins; one reading as zeros is kept as the address-key
    // fallback.
    const u8* model = read(model_buffer, 20 * 4, 4);
    if (!model) {
        return;
    }
    const u32 base = *reinterpret_cast<const u32*>(model);
    u32 palette = ~0u;
    u32 zero_palette = ~0u;
    for (u32 b = 0; b < vs.buffers.size(); ++b) {
        if (b == model_buffer || vs.buffers[b].IsSpecial()) continue;
        const auto sharp = vs.buffers[b].GetSharp(vs);
        const u32 size = sharp.GetSize();
        if (!sharp.Valid() || sharp.GetStride() != 16 || size == 864) continue;
        if (Motion::ClassifyBuffer(size) == Motion::BufferRole::Other && size <= 16384) continue;
        const u8* root_matrix = read(b, u64(base) * 48, 48);
        if (!root_matrix) {
            continue; // the root lies beyond this buffer: not the draw's palette
        }
        if (std::all_of(root_matrix, root_matrix + 48, [](u8 byte) { return byte == 0; })) {
            if (zero_palette == ~0u) {
                zero_palette = b;
            }
            continue;
        }
        if (palette != ~0u) {
            return; // ambiguous: two palettes with live matrices
        }
        palette = b;
    }
    if (palette != ~0u) {
        if (const auto root = bones(palette, base)) {
            out.push_back(*root);
            translation(palette, base);
        }
        return;
    }
    // Only zeros (the 9da6aacb shells): the GPU fills the palette later, and a real transform
    // is never the zero matrix. Hashing zeros would give every copy of the mesh one key, and
    // the copies would fight over one entry. Such a draw is keyed by its root matrix's
    // address instead: stable per object while it lives, distinct per copy.
    if (zero_palette != ~0u) {
        const u64 address = vs.buffers[zero_palette].GetSharp(vs).base_address + u64(base) * 48;
        out.push_back(XXH3_64bits(&address, sizeof(address)));
        rt_gpu_root = address;
        rt_character_root = address;
        if (positions) {
            positions->push_back({});
        }
    }
}

void Rasterizer::RtNoteAlbedo(const Shader::Info* fs, u64 triangles) {
    if (!fs) {
        return;
    }
    const auto& albedo = fs->rt_albedo;
    const bool valid = albedo.valid && albedo.image < fs->images.size();
    rt_albedo_shaders.Note(fs->pgm_hash,
                           valid || fs->rt_program.valid ? Rt::Skip::AlphaTested
                                                         : Rt::Skip::AlphaToMask,
                           triangles);
    if (!valid) {
        return;
    }
    const auto sharp = fs->images[albedo.image].GetSharp(*fs);
    if (!sharp.base_address) {
        return;
    }
    auto& texture = rt_albedo_textures[XXH3_64bits(&sharp, sizeof(sharp))];
    if (!texture.draws) {
        texture.width = u32(sharp.width) + 1;
        texture.height = u32(sharp.height) + 1;
        texture.levels = sharp.NumLevels();
        texture.data_format = u32(sharp.GetDataFmt());
        texture.num_format = u32(sharp.GetNumberFmt());
    }
    ++texture.draws;
}

void Rasterizer::NoteRtSkip(const GraphicsPipeline* pipeline, Rt::Skip reason) {
    const auto& regs = Regs();
    rt_skips.Note(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash, reason,
                  u64(regs.num_indices / 3) * regs.num_instances.NumInstances());
}

// The models drawn live (traced as a character every frame, or left out as unstable) while a
// still copy of the same model is traced from the cache: the candidates for one object standing
// in the scene twice. A batch shows its buffers' sizes and its mesh's highest bone, which is
// what RtInstancePlacements admits a batch by. Models whose still copy is out of the scene
// (idle characters once captured) are only counted.
void Rasterizer::ReportRtLiveTwins() {
    if (rt_live_draws.empty() || !rt_cache) {
        rt_live_draws.clear();
        return;
    }
    // The still entries by model: pixel shader, indices and vertices of one copy.
    const auto model = [](u32 ps, u32 indices, u32 vertices) {
        const u32 words[3] = {ps, indices, vertices};
        return XXH3_64bits(words, sizeof(words));
    };
    std::unordered_map<u64, u32> still;
    const auto entries = rt_cache->Entries();
    for (u32 e = 0; e < entries.size(); ++e) {
        const auto& entry = entries[e];
        if (entry.ready && entry.bounded && !entry.evicted && !entry.dynamic) {
            still.try_emplace(model(u32(entry.pixel_shader), entry.indices, entry.vertices), e);
        }
    }
    std::vector<std::pair<const RtLiveDraw*, u32>> twins;
    size_t untraced = 0;
    for (const auto& [key, row] : rt_live_draws) {
        const auto copy = still.find(model(row.ps, row.index_count, row.vertices));
        if (copy == still.end()) {
            continue;
        }
        const auto& entry = entries[copy->second];
        if (entry.superseded || entry.hidden || entry.gone) {
            ++untraced;
        } else {
            twins.emplace_back(&row, copy->second);
        }
    }
    std::ranges::sort(twins, [](const auto& a, const auto& b) {
        return a.first->draws * a.first->index_count * a.first->instances >
               b.first->draws * b.first->index_count * b.first->instances;
    });
    if (!twins.empty() || untraced != 0) {
        std::printf("RT capture: models drawn live in the last 600 frames with a still copy "
                    "traced too: %zu (the largest first); %zu more with a still copy not "
                    "traced\n",
                    twins.size(), untraced);
    }
    const u64 frame = rt_cache->Frame();
    for (size_t i = 0; i < twins.size() && i < 16; ++i) {
        const auto& [row, e] = twins[i];
        const auto& entry = entries[e];
        std::printf("  vs %08x ps %08x x%u, %u tris, %u vertices: %llu draws %s; ", row->vs,
                    row->ps, row->instances, row->index_count / 3, row->vertices,
                    (unsigned long long)row->draws, row->unstable ? "unstable" : "dynamic");
        if (row->record_bytes != 0 || row->matrix_bytes != 0) {
            std::printf("a batch: records %u bytes, matrices %u bytes, ", row->record_bytes,
                        row->matrix_bytes);
            if (row->skin_bones >= 2) {
                std::printf("%u bones a vertex; ", row->skin_bones);
            } else if (row->top_bone) {
                std::printf("highest bone %u; ", *row->top_bone);
            } else {
                std::printf("bones unread; ");
            }
        }
        std::printf("still copy: entry %u (vs %08x, drawn %llu frames ago)\n", e,
                    u32(entry.key.shader), (unsigned long long)(frame - entry.last_seen));
    }
    rt_live_draws.clear();
}

// Reports which animated draws get object motion vectors for the upscaler (Ray
// Reconstruction). The motion variant is chosen by palette size (vk_pipeline_cache.cpp), while
// the RT scene calls a draw animated by what was seen moving. Largest triangle counts first.
void Rasterizer::ReportRtMotionCover() {
    if (rt_motion_cover.empty()) {
        return;
    }
    std::vector<std::pair<u64, RtMotionCover>> rows(rt_motion_cover.begin(),
                                                    rt_motion_cover.end());
    rt_motion_cover.clear();
    const auto all = [](const RtMotionCover& r) {
        return r.triangles[0] + r.triangles[1] + r.triangles[2];
    };
    std::sort(rows.begin(), rows.end(),
              [&](const auto& a, const auto& b) { return all(a.second) > all(b.second); });
    RtMotionCover sum;
    for (const auto& [key, row] : rows) {
        for (size_t i = 0; i < 3; ++i) {
            sum.draws[i] += row.draws[i];
            sum.triangles[i] += row.triangles[i];
        }
    }
    const double total = double(std::max<u64>(all(sum), 1));
    std::printf("Object motion cover: animated G-buffer draws of the last 600 frames: vectors "
                "%llu draws (%.1f%% of the triangles), palette unchanged or no room %llu "
                "(%.1f%%), no motion variant %llu (%.1f%%); by vertex shader:\n",
                (unsigned long long)sum.draws[2], 100.0 * double(sum.triangles[2]) / total,
                (unsigned long long)sum.draws[1], 100.0 * double(sum.triangles[1]) / total,
                (unsigned long long)sum.draws[0], 100.0 * double(sum.triangles[0]) / total);
    for (size_t i = 0; i < rows.size() && i < 16; ++i) {
        const auto& [key, row] = rows[i];
        std::printf("  vs %08x %-8s %-7s vectors %7llu draws %10llu triangles, unchanged %7llu "
                    "/ %10llu, no variant %7llu / %10llu\n",
                    u32(key), (key >> 63) != 0 ? "unstable" : "dynamic",
                    ((key >> 62) & 1) != 0 ? "discard" : "opaque",
                    (unsigned long long)row.draws[2], (unsigned long long)row.triangles[2],
                    (unsigned long long)row.draws[1], (unsigned long long)row.triangles[1],
                    (unsigned long long)row.draws[0], (unsigned long long)row.triangles[0]);
    }
}

// Every 600 frames in an RT area: the G-buffer draws by vertex shader and capture outcome,
// largest triangle counts first.
void Rasterizer::ReportRtSkips() {
    static u64 frames = 0;
    if (rt_skips.Empty() || ++frames % 600 != 0) {
        return;
    }
    // Retire the same reporting window without sorting the shader and mesh tables.
    if (!BbPtLog::Detailed()) {
        rt_bone_counts = {};
        rt_skips.Clear();
        rt_live_draws.clear();
        rt_motion_cover.clear();
        rt_alpha_shaders.Clear();
        rt_albedo_shaders.Clear();
        return;
    }
    std::printf("RT capture: single-object keys over several bones %llu, root only (beyond the "
                "palette) %llu; %zu vertex ranges scanned for bones\n",
                (unsigned long long)rt_bone_counts[0], (unsigned long long)rt_bone_counts[1],
                rt_max_bones.size());
    rt_bone_counts = {};
    // The world boxes of the meshes marked Water. Next to the palette positions of the unstable
    // and dynamic draws, they show which draws sit in the water.
    if (rt_marks && rt_cache) {
        const auto& marks = rt_marks->EntryMarks();
        const auto entries = rt_cache->Entries();
        for (size_t e = 0; e < marks.size() && e < entries.size(); ++e) {
            if ((marks[e] & RtMeshMarks::Water) != 0 && entries[e].bounded) {
                std::printf("RT capture: water entry %zu: box (%.2f %.2f %.2f) - (%.2f %.2f "
                            "%.2f)\n",
                            e, entries[e].min[0], entries[e].min[1], entries[e].min[2],
                            entries[e].max[0], entries[e].max[1], entries[e].max[2]);
            }
        }
    }
    std::printf("RT capture: G-buffer draws of the last 600 frames by vertex shader and outcome:\n");
    for (const auto& row : rt_skips.Top(24)) {
        std::printf("  vs %016llx %-12s %8llu draws %11llu triangles\n",
                    (unsigned long long)row.shader, Rt::SkipName(row.reason),
                    (unsigned long long)row.draws, (unsigned long long)row.triangles);
    }
    rt_skips.Clear();
    ReportRtLiveTwins();
    ReportRtMotionCover();
    std::printf("RT capture: alpha-tested draws of the last 600 frames by pixel shader:\n");
    for (const auto& row : rt_alpha_shaders.Top(16)) {
        std::printf("  ps %016llx %-14s %8llu draws %11llu triangles\n",
                    (unsigned long long)row.shader,
                    row.reason == Rt::Skip::AlphaTested ? "understood" : "not understood",
                    (unsigned long long)row.draws, (unsigned long long)row.triangles);
    }
    rt_alpha_shaders.Clear();
    // Textures at ray hits, step 0: the albedo the analysis reproduces, and its textures.
    u64 understood = 0, total = 0;
    for (const auto& row : rt_albedo_shaders.Top(1u << 20)) {
        total += row.triangles;
        if (row.reason == Rt::Skip::AlphaTested) {
            understood += row.triangles;
        }
    }
    std::printf("RT albedo: G-buffer draws of the last 600 frames: %.1f%% of the triangles with "
                "the albedo reproduced; by pixel shader:\n",
                total ? 100.0 * double(understood) / double(total) : 0.0);
    for (const auto& row : rt_albedo_shaders.Top(16)) {
        std::printf("  ps %016llx %-14s %8llu draws %11llu triangles\n",
                    (unsigned long long)row.shader,
                    row.reason == Rt::Skip::AlphaTested ? "understood" : "not understood",
                    (unsigned long long)row.draws, (unsigned long long)row.triangles);
    }
    rt_albedo_shaders.Clear();
    // Sizes by the larger side, and formats.
    std::array<u32, 6> sizes{}; // <= 128, 256, 512, 1024, 2048, larger
    std::map<std::pair<u32, u32>, u32> formats;
    for (const auto& [key, t] : rt_albedo_textures) {
        const u32 side = std::max(t.width, t.height);
        const u32 bucket = side <= 128 ? 0 : side <= 256 ? 1 : side <= 512 ? 2 : side <= 1024 ? 3
                                                                : side <= 2048 ? 4 : 5;
        ++sizes[bucket];
        ++formats[{t.data_format, t.num_format}];
    }
    std::string format_list;
    for (const auto& [format, n] : formats) {
        const auto data = AmdGpu::NameOf(AmdGpu::DataFormat(format.first));
        const auto num = AmdGpu::NameOf(AmdGpu::NumberFormat(format.second));
        char item[96];
        std::snprintf(item, sizeof(item), " %.*s/%.*s %u", int(data.size()), data.data(),
                      int(num.size()), num.data(), n);
        format_list += item;
    }
    std::printf("RT albedo: %zu distinct albedo textures since the start; larger side <=128 %u, "
                "256 %u, 512 %u, 1024 %u, 2048 %u, more %u; formats:%s\n",
                rt_albedo_textures.size(), sizes[0], sizes[1], sizes[2], sizes[3], sizes[4],
                sizes[5], format_list.c_str());
}

void Rasterizer::DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                                    const IndirectDraw& indirect) {
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    const VAddr count_address = indirect.count;
    const u32 stride = indirect.stride;
    const u32 max_count = indirect.max_count;

    // Indirect arguments may be GPU-written: leave these draws on camera fallback.
    motion_draw = false;
    motion_geometry = 0;
    rt_draw = false;
    push_data.motion_param = 0;
    PrepareRenderState(pipeline);
    if (SkipOutputlessDraw(pipeline)) {
        ResetBindings(false);
        return;
    }
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first, viewport.xscale * 2,
                         viewport.yscale * 2);
    }
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(indirect.args, stride * max_count, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth()) {
        draw_jitter = upscaler->Jitter();
    }
    SetProjectionJitter(push_data, Regs(), draw_jitter);
    const auto* marked_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    RtBounce::SpriteTexture circular_sprite{};
    const auto& settings = BbSettings::Get();
    const auto& key = pipeline->GetGraphicsKey();
    if (marked_ps && marked_ps->pgm_hash == RtCircularParticles::PixelShader &&
        key.particle_light && !key.motion_vectors && !key.rt_capture && rt_bounce &&
        settings.rt_shadows && settings.rt_path && rt_path_recorded && rt_bounce_done &&
        !rt_second_view && rt_cache && rt_cache->Active()) {
        using Blend = AmdGpu::BlendControl;
        const auto& blend = key.blend_controls[0];
        const bool additive = blend.enable && blend.color_func == Blend::BlendFunc::Add &&
                              blend.color_src_factor == Blend::BlendFactor::SrcAlpha &&
                              blend.color_dst_factor == Blend::BlendFactor::One;
        const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        // This shader pair also draws a different effect, so check the sprite's descriptor.
        if (RtCircularParticles::IsDraw(vs, marked_ps->pgm_hash, is_indexed, count_address != 0,
                                        max_count, additive) &&
            marked_ps->images.size() == 1) {
            const auto& image = marked_ps->images.front();
            const auto sharp = image.GetSharp(*marked_ps);
            const bool bc7_unorm = sharp.GetDataFmt() == AmdGpu::DataFormat::FormatBc7 &&
                                   sharp.GetNumberFmt() == AmdGpu::NumberFormat::Unorm;
            const bool storage_image =
                image.is_written || image.is_atomic ||
                image.mip_fallback_mode != Shader::MipStorageFallbackMode::None;
            if (RtCircularParticles::IsTexture(sharp.Address(), u32(sharp.width) + 1,
                                              u32(sharp.height) + 1, bc7_unorm,
                                              u32(marked_ps->images.size()), storage_image) &&
                std::ranges::none_of(pipeline->GetStages(), [](const auto* stage) {
                    return stage &&
                           (std::ranges::any_of(stage->buffers, [](const auto& b) {
                                return b.is_written;
                            }) ||
                            std::ranges::any_of(stage->images, [](const auto& i) {
                                return i.is_written || i.is_atomic;
                            }));
                })) {
                // Use the same texture fingerprint as the Effect textures picker.
                circular_sprite = SpriteTextureOf(pipeline, nullptr);
                if (circular_sprite.key != 0) {
                    push_data.motion_param = rt_bounce->IndirectParticleMode(circular_sprite);
                }
            }
        }
    }
    pipeline->BindResources(set_writes, push_data);
    // Indirect motion draws use the zero parameter record (camera-only fallback),
    // but the SSBO shader still requires its parameter/history descriptors.
    if (pipeline->GetGraphicsKey().motion_vectors)
        object_motion->BindParameters(pipeline->GetLayout());
    UpdateDynamicState(pipeline, is_indexed);
    StencilTrace(Regs(), pipeline);
    MarkPass(pipeline, state);
    scheduler.BeginRendering(state);

    ASSERT(stride == (is_indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand)));
    // An indirect water draw is never path traced afterwards (only DrawRecord's draws are), so
    // it uses the game's own shader (GraphicsPipeline::GameHandle).
    const vk::Pipeline handle = pipeline->GameHandle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const vk::Buffer counts = count_address != 0 ? count_buffer->Handle() : vk::Buffer{};
    const u64 counts_offset = count_address != 0 ? count_offset : 0;
    const u32 checkpoint = Checkpoints::Note("draw indirect vs/ps/count",
                                       pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                                       marked_ps ? marked_ps->pgm_hash : 0, max_count);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        Checkpoints::Start(cmdbuf, checkpoint);
        if (is_indexed) {
            if (counts) {
                cmdbuf.drawIndexedIndirectCount(args, args_offset, counts, counts_offset, max_count,
                                                stride);
            } else {
                cmdbuf.drawIndexedIndirect(args, args_offset, max_count, stride);
            }
        } else if (counts) {
            cmdbuf.drawIndirectCount(args, args_offset, counts, counts_offset, max_count, stride);
        } else {
            cmdbuf.drawIndirect(args, args_offset, max_count, stride);
        }
        Checkpoints::Finish(cmdbuf, checkpoint);
    });
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    BbStats::dispatches.fetch_add(1, std::memory_order_relaxed);
    // bbport: like draws, handed to the draw recording thread after the pipeline selection.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedDispatch);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        PostDraw(pipeline, nullptr, false, 0, &CsRegs());
        return;
    }
    DispatchRecord(pipeline);
}

void Rasterizer::DispatchRecord(const ComputePipeline* pipeline) {
    FrameCapture::Poll();
    gbuffer_draw = false;

    scheduler.PopPendingOperations();

    const auto& cs_program = CsRegs();

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    // After the resource binding: its transfers (image uploads, downloads) mark themselves.
    const auto mark = [&] {
        if (auto* profiler = GpuProfiler::Get()) {
            profiler->Mark(cs.pgm_hash ^ 0xD15Aull, [&] {
                return fmt::format("dispatch cs {:016x} ({}x{}x{} groups)", cs.pgm_hash,
                                   cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
            });
        }
    };
    if (upscaler->Enabled()) {
        if (upscaler->SceneFinished(cs.pgm_hash)) {
            OnSceneFinished();
        }
        upscaler->OnDispatch(cs.pgm_hash);
    }
    if (ExecuteShaderHLE(cs, Regs(), cs_program, *this)) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    mark();
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const u32 dim_x = cs_program.dim_x, dim_y = cs_program.dim_y, dim_z = cs_program.dim_z;
    if (FrameCapture::Active()) {
        FrameCapture::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
    }
    const u32 checkpoint = Checkpoints::Note("dispatch cs/groups", cs.pgm_hash, 0, u64(dim_x) * dim_y * dim_z);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        Checkpoints::Start(cmdbuf, checkpoint);
        cmdbuf.dispatch(dim_x, dim_y, dim_z);
        Checkpoints::Finish(cmdbuf, checkpoint);
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    // bbport: handed to the recording thread like direct dispatches.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        const IndirectDraw indirect = {address + offset, 0, size, 1};
        PostDraw(pipeline, nullptr, false, 0, &CsRegs(), &indirect);
        return;
    }
    DispatchIndirectRecord(pipeline, address + offset, size);
}

void Rasterizer::DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr address,
                                        u32 size) {
    scheduler.PopPendingOperations();
    const u32 offset = 0;

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();

    // bbport: the group counts go through the check first (vk_indirect_guard.h): counts the game's
    // shaders left as nonsense (billions of groups) hung the GPU until Windows reset it. Recorded
    // before the dispatch's own bindings, which the check's pipeline layout would disturb.
    const u64 hash = pipeline->GetStage(Shader::SwStage::Compute).pgm_hash;
    vk::Buffer args = buffer->Handle();
    u64 args_offset = base;
    if (indirect_guard->Enabled() && size >= 3 * sizeof(u32) && (base & 3) == 0 &&
        !BbToggle::Disabled(BbToggle::IndirectDispatchCheck)) {
        indirect_guard->Poll();
        std::array<vk::DescriptorBufferInfo, 3> check_buffers;
        IndirectGuard::Push check_push;
        const auto checked = indirect_guard->Prepare(args, base, hash, address + offset,
                                                     check_buffers, check_push);
        scheduler.Record([&objects = indirect_guard->GetObjects(), check_buffers,
                          check_push](vk::CommandBuffer cmdbuf) {
            IndirectGuard::Record(cmdbuf, objects, check_buffers, check_push);
        });
        args = checked.buffer;
        args_offset = checked.offset;
    }
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const u32 checkpoint = Checkpoints::Note("dispatch indirect cs", hash);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        Checkpoints::Start(cmdbuf, checkpoint);
        cmdbuf.dispatchIndirect(args, args_offset);
        Checkpoints::Finish(cmdbuf, checkpoint);
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

void Rasterizer::MaybeSubmitEarly() {
    static const bool enabled = [this] {
        const char* env = std::getenv("BB_EARLY_SUBMIT");
        if (!env || (env[0] != '1' && std::strcmp(env, "force") != 0)) {
            return false;
        }
        // bbport: slower on AMD (RX 9070 XT, Ebrietas at 144 FPS: render latency 13 -> 19-23 ms,
        // walking 106 -> 90 FPS), where the driver's own submission already overlaps: off there
        // unless BB_EARLY_SUBMIT=force.
        if (instance.GetPhysicalDevice().getProperties().vendorID == 0x1002 &&
            std::strcmp(env, "force") != 0) {
            std::printf("Early submit: off on AMD (slower there; BB_EARLY_SUBMIT=force turns it on)\n");
            return false;
        }
        std::printf("Early submit: on\n");
        return true;
    }();
    if (!enabled) {
        return;
    }
    // At least a millisecond of recording and a few draws per part: each submission waits for
    // the recording thread (Scheduler::SubmitExecution), so many small ones would cost more
    // than the GPU gains by starting early.
    constexpr u32 MinDraws = 48;
    constexpr auto MinTime = std::chrono::microseconds(1000);
    if (++draws_since_submit < MinDraws) {
        return;
    }
    if (std::chrono::steady_clock::now() - last_submit < MinTime) {
        return;
    }
    Flush();
}

u64 Rasterizer::Flush() {
    draws_since_submit = 0;
    last_submit = std::chrono::steady_clock::now();
    DrainDrawPipe();
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    DrainDrawPipe();
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    DrainDrawPipe();
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    buffer_cache.RunArenaCollector();
    runtime.TickFrame();
}

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!bind_prepared || BbToggle::Disabled(BbToggle::PreparedResources)) {
        return nullptr;
    }
    for (u32 i = 0; i < bind_prepared->num_stages; ++i) {
        const auto& candidate = bind_prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // A spinning helper pays off only with cores to spare (the recording thread spins too).
    const char* env = std::getenv("BB_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Measured neutral on 16 threads (docs/parallel_gpu.md): opt-in.
    return false;
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (pipeline->IsCompute() || !bind_helper.Available() || FrameCapture::Active() ||
        BbToggle::Disabled(BbToggle::TextureBindHelper) ||
        BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
        BbToggle::Disabled(BbToggle::UpdateImageFastPath)) {
        return false;
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Capture the sun table and its matching class image on the same thread.
        if (stage->sw_stage == Shader::SwStage::Fragment &&
            u32(stage->pgm_hash) == RtBaked::SunShader && BbSettings::Get().rt_path &&
            !BbSettings::Get().rt_gi_camera_light_off) {
            return false;
        }
        // Mip arrays make the descriptor layout depend on the T#s.
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
    }
    return true;
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        const auto& entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        if (entry.found_generation != generation) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        if (!self.TexturesBindableOnHelper(*stage.info, stage.prepared)) {
            return;
        }
        auto binding = stage.binding;
        u32 write_index = stage.write_index;
        self.BindTextures(*stage.info, stage.prepared, binding, write_index, task.barrier, true);
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();
    // bbport: G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    sampler_lod_bias = 0.0f;
    if (!pipeline->IsCompute() && !BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        sampler_lod_bias = upscaler->SceneMipBias();
        static float reported = 0.0f;
        if (sampler_lod_bias != reported) {
            reported = sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", sampler_lod_bias);
        }
    }

    bool uses_dma = false;

    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(Regs());
    if (!HelperEligible(pipeline)) {
        ++helper_serial;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                              stage->samplers.size());
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            BindBuffers(*stage, prepared, binding, push_data, set_write_index);
            BindTextures(*stage, prepared, binding, set_write_index, needs_barrier);
            uses_dma |= stage->uses_dma;
        }
    } else {
        // bbport: textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            set_writes.resize(set_writes.size() + num_descriptors);
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, texture_binding,
                                       set_write_index + num_buffers};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, push_data, stage.write_index);
        }
        if (draw_inputs.pending && !BbToggle::Disabled(BbToggle::EarlyDrawInputs)) {
            ResolveVertexBuffers(draw_inputs.pipeline, draw_inputs.prepared);
            if (draw_inputs.is_indexed) {
                ResolveIndexBuffer(draw_inputs.index_offset);
            }
            draw_inputs.resolved = true;
        }
        bind_helper.Join();
        needs_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, needs_barrier);
        }
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers();
}

void Rasterizer::EmitVertexBuffers() {
    // bbport: only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw).
    auto& v = vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const u32 num_buffers = v.num_buffers;
    scheduler.ReserveRecordData(
        v.bindings.size() * sizeof(v.bindings[0]) + v.attributes.size() * sizeof(v.attributes[0]) +
        num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 128);
    if (dynamic_input) {
        scheduler.Record([bindings = scheduler.RecordData(std::span<const vk::VertexInputBindingDescription2EXT>{v.bindings.data(), v.bindings.size()}),
                          attributes = scheduler.RecordData(std::span<const vk::VertexInputAttributeDescription2EXT>{
                              v.attributes.data(), v.attributes.size()})](
                             vk::CommandBuffer cmdbuf) {
            cmdbuf.setVertexInputEXT(bindings, attributes);
        });
    }
    if (num_buffers == 0) {
        return;
    }
    const auto buffers = scheduler.RecordData(std::span<const vk::Buffer>{v.host_buffers.data(), num_buffers});
    const auto offsets = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_offsets.data(), num_buffers});
    if (dynamic_input) {
        scheduler.Record([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
        });
        return;
    }
    const auto sizes = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_sizes.data(), num_buffers});
    const auto strides = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_strides.data(), num_buffers});
    scheduler.Record([num_buffers, buffers, offsets, sizes, strides](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                  strides.data());
    });
}

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    const auto& regs = Regs();
    auto& v = vertex_binds;
    v.num_buffers = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    auto& attributes = v.attributes;
    auto& bindings = v.bindings;
    attributes.clear();
    bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !BbToggle::Disabled(BbToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    // bbport: TryPreparedPipeline compared the V#s when the pipeline was chosen, but a write
    // queued before this draw (WriteData, DMA) can change the table after that. Stale addresses
    // or strides stretch polygons across the screen: the V#s are read again then (from
    // Jgamrot/bloodborne_pc 54b2ca589e and SpartanPort bc78995e).
    if (ready &&
        !fetch->SharpsUnchanged(pipeline->GetStage(Shader::SwStage::Vertex), ready->buffers)) {
        NoteStaleVertexInputs();
        ready = nullptr;
    }
    if (ready) {
        attributes.assign(ready->attributes, ready->attributes + ready->count);
        bindings.assign(ready->bindings, ready->bindings + ready->count);
        guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
    } else {
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }
    if ((motion_draw || rt_draw) && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        motion_geometry = ready ? ready->buffers_hash
                                : XXH3_64bits(guest_buffers.data(),
                                              guest_buffers.size() * sizeof(AmdGpu::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
        }
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    VertexInputs<BufferRange> ranges_merged{};
    if (ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges_merged.emplace_back(ready->ranges[i].base, ready->ranges[i].end);
        }
    } else {
        for (const auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
            }
        }
    }

    // Merge connecting ranges together
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
    }

    // Bind vertex buffers
    auto& host_buffers = v.host_buffers;
    auto& host_offsets = v.host_offsets;
    auto& host_sizes = v.host_sizes;
    auto& host_strides = v.host_strides;
    u32 stream_with_memory = 0;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                ready ? ranges_merged.begin() + ready->range_index[stream_with_memory++]
                      : std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                            return buffer.base_address >= range.base_address &&
                                   buffer.base_address < range.end_address;
                        });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(LiverpoolToVK::VertexInputStride(buffer));
    }

    v.num_buffers = static_cast<u32>(guest_buffers.size());
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    scheduler.Record([handle = index_bind.handle, offset = index_bind.offset,
                      size = index_bind.size, type = index_bind.type,
                      maint5 = instance.IsMaintenance5Supported()](vk::CommandBuffer cmdbuf) {
        if (maint5) {
            cmdbuf.bindIndexBuffer2KHR(handle, offset, size, type);
        } else {
            cmdbuf.bindIndexBuffer(handle, offset, type);
        }
    });
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    const auto& regs = Regs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr base_address = regs.index_base_address.Address<VAddr>();
    const VAddr index_address = base_address + u64(index_offset) * index_size;

    // Bind index buffer.
    // bbport: a null index base or an unmapped range binds nothing (VK_KHR_maintenance6) or a
    // zero buffer, and the bound range is clamped to mapped memory (from Jgamrot/yharnam-pc
    // f62b114e, upstream shadPS4).
    const u64 requested_size = u64(regs.num_indices) * index_size;
    const u64 mapped_size =
        base_address != 0 ? memory->ClampRangeSize(index_address, requested_size) : 0;
    u32 index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    if (index_buffer_size != 0) {
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
        index_buffer = buffer->Handle();
        buffer_offset = offset;
    } else if (!instance.IsMaintenance6Supported()) {
        const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
        index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
        needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size);
        if (bound_buffers.size() < bound_buffers.capacity()) {
            bound_buffers.emplace_back(null_buffer, 0, index_buffer_size, false);
        }
        index_buffer = null_buffer->Handle();
    }
    index_bind = {index_buffer, buffer_offset, index_buffer_size, index_type};
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
    // bbport: the draw or dispatch is recorded: its writes belong to the current submission.
    buffer_cache.CloseGpuWrites();
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers (plus optional flatbuf; bbport: from
    // Jgamrot/yharnam-pc f62b114e, upstream shadPS4)
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers (plus optional flatbuf; bbport: from
    // Jgamrot/yharnam-pc f62b114e, upstream shadPS4)
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

namespace {
/// The game's tonemap (PS 5e67d866; docs/RT_SHADOWS.md, "RT GI v2: light from the picture, eye
/// adaptation, glass"): the HDR scene x c[616] (exposure) and a grade, then 1 - exp(-x c[832]).
/// Logged when the exposure changes or every 1200 binds.
constexpr u32 TonemapShader = 0x5e67d866u;
/// The bright pass of the game's bloom (PS 4eb5a42f): brightness = mean(rgb x c[616-618]); over
/// the threshold c[627] the excess e blooms as c[839] x (e + sqrt(e (c[836] + e) + 1) - 1).
/// Logged when the threshold changes or every 1200 binds.
constexpr u32 BloomShader = 0x4eb5a42fu;
void NoteBloom(const float* c, u64 bytes) {
    if (bytes < 840 * sizeof(float)) {
        return;
    }
    static float reported = -1.0f;
    static u32 binds = 0;
    ++binds;
    const bool changed = std::abs(c[627] - reported) > 0.02f * std::abs(reported);
    if (!(changed && binds >= 60) && binds < 1200) {
        return;
    }
    binds = 0;
    reported = c[627];
    std::printf("RT bloom: threshold c627 %.4f over rgb x c616-618 %.4f %.4f %.4f, curve c836 "
                "%.4f, amount c839 %.4f, tint c620-622 %.3f %.3f %.3f\n",
                c[627], c[616], c[617], c[618], c[836], c[839], c[620], c[621], c[622]);
}
void NoteTonemap(const float* c, u64 bytes) {
    if (bytes < 834 * sizeof(float)) {
        return;
    }
    static float reported = -1.0f;
    static u32 binds = 0;
    ++binds;
    const float exposure = c[616];
    const bool changed = std::abs(exposure - reported) > 0.02f * std::abs(reported);
    if (!(changed && binds >= 60) && binds < 1200) {
        return;
    }
    binds = 0;
    reported = exposure;
    std::printf("RT tonemap: exposure c616-617 %.4f %.4f, curve c832-833 %.4f %.4f, c808-810 "
                "%.3f %.3f %.3f, c744-748 %.3f %.3f %.3f %.3f %.3f, c752-756 %.3f %.3f %.3f %.3f "
                "%.3f, c620-623 %.3f %.3f %.3f %.3f\n",
                c[616], c[617], c[832], c[833], c[808], c[809], c[810], c[744], c[745], c[746],
                c[747], c[748], c[752], c[753], c[754], c[755], c[756], c[620], c[621], c[622],
                c[623]);
}
} // namespace

RtBaked::SunScan Rasterizer::RtSunScan() const {
    const bool path = BbSettings::Get().rt_path;
    return {.enabled = path && rt_sun_valid,
            .remove_fill = path,
            .remove_camera_light = path && BbSettings::Get().rt_gi_camera_light_off,
            .sun = rt_sun,
            .main_view = !rt_second_view};
}

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index) {
    if (rt_baked && stage.sw_stage == Shader::SwStage::Fragment &&
        u32(stage.pgm_hash) == RtBaked::SunShader) {
        rt_baked->InvalidateCameraLight();
    }
    const u64 alignment = instance.StorageMinAlignment();
    for (u32 buffer_index = 0; buffer_index < stage.buffers.size(); ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        const RingBinding* ring = num_ring_stages ? FindRingBinding(stage, buffer_index) : nullptr;
        if (ring) {
            // Copied by the GPU command thread into the constant ring (read-only).
            vk::Buffer fog_scaled{}; // the combine's fog table scaled (RtBounce::ScaleGameFog)
            if (!desc.IsSpecial()) {
                if (ring->size == 864 && gbuffer_draw &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    camera_motion->OnConstants(reinterpret_cast<const float*>(ring->address));
                    // RT capture reads guest memory, not the ring copy. The ring is GPU memory,
                    // which the CPU reads very slowly, and the camera in guest memory matches
                    // the ring copy (docs/RT_SHADOWS.md).
                    NoteRtConstants(stage, reinterpret_cast<const float*>(ring->address));
                }
                if (rt_draw && rt_forward_pane_draw && ring->size == 864 &&
                    stage.sw_stage == Shader::SwStage::Vertex &&
                    memory->IsValidGpuMapping(ring->address, 0) &&
                    memory->ClampRangeSize(ring->address, ring->size) == ring->size) {
                    NoteRtConstants(stage, reinterpret_cast<const float*>(ring->address));
                }
                if (ring->size == 864 && rt_second_view_draw &&
                    stage.sw_stage == Shader::SwStage::Vertex &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    NoteMirrorCamera(reinterpret_cast<const float*>(ring->address));
                }
                if (rt_bounce && !rt_second_view && stage.uses_rt_lamps &&
                buffer_index == stage.rt_lamp_buffer &&
                    ring->size >= stage.rt_lamp_lights * 64 &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    rt_bounce->NoteLights(reinterpret_cast<const float*>(ring->address),
                                          stage.rt_lamp_lights, stage.rt_lamp_family_b);
                }
                if (rt_baked && buffer_index == 0 && u32(stage.pgm_hash) == RtBaked::SunShader &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    rt_baked->NoteSunTable(reinterpret_cast<const float*>(ring->address),
                                           memory->ClampRangeSize(ring->address, ring->size),
                                           constant_ring->Handle(), ring->offset, RtSunScan());
                }
                if (rt_baked && buffer_index == 0 && u32(stage.pgm_hash) == RtBaked::FogShader &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    rt_baked->NoteFogTable(reinterpret_cast<const float*>(ring->address),
                                           memory->ClampRangeSize(ring->address, ring->size),
                                           constant_ring->Handle(), ring->offset);
                }
                // The water surface pass applies the combine's fog itself: the forward water
                // draws come after the combine, so the game's fog never covers them.
                if (rt_bounce && !rt_second_view && buffer_index == 0 &&
                    u32(stage.pgm_hash) == RtBaked::FogShader &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    fog_scaled =
                        rt_bounce->NoteFogTable(constant_ring->Handle(), ring->offset,
                                                memory->ClampRangeSize(ring->address, ring->size));
                }
                if (buffer_index == 0 && u32(stage.pgm_hash) == TonemapShader &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    NoteTonemap(reinterpret_cast<const float*>(ring->address),
                                memory->ClampRangeSize(ring->address, ring->size));
                }
                if (buffer_index == 0 && u32(stage.pgm_hash) == BloomShader &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    NoteBloom(reinterpret_cast<const float*>(ring->address),
                              memory->ClampRangeSize(ring->address, ring->size));
                }
                // Frame capture: ring-bound constants too (from guest memory, like above).
                if (FrameCapture::Active() && ring->address != 0 && ring->size != 0 &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, ring->address,
                                         reinterpret_cast<const void*>(ring->address),
                                         memory->ClampRangeSize(ring->address, ring->size));
                }
                push_data.AddOffset(binding.buffer, 0);
            }
            if (fog_scaled) {
                buffer_infos.emplace_back(fog_scaled, 0, ring->size);
            } else {
                buffer_infos.emplace_back(constant_ring->Handle(), ring->offset, ring->size);
            }
        } else if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatUserData().size() * sizeof(u32);
                if (FrameCapture::Active()) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, 0,
                                         stage.FlatUserData().data(), ubo_size);
                }
                const u64 offset =
                    vk_buffer.Copy(stage.FlatUserData().data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (Regs().clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = Regs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = CsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp =
                prepared ? prepared->buffer_sharps[buffer_index] : desc.GetSharp(stage);
            if (vsharp.GetSize() == 864 && gbuffer_draw &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                camera_motion->OnConstants(reinterpret_cast<const float*>(vsharp.base_address));
                NoteRtConstants(stage, reinterpret_cast<const float*>(vsharp.base_address));
            }
            if (rt_draw && rt_forward_pane_draw && vsharp.GetSize() == 864 &&
                stage.sw_stage == Shader::SwStage::Vertex &&
                memory->IsValidGpuMapping(vsharp.base_address, 0) &&
                memory->ClampRangeSize(vsharp.base_address, 864) == 864) {
                NoteRtConstants(stage, reinterpret_cast<const float*>(vsharp.base_address));
            }
            if (vsharp.GetSize() == 864 && rt_second_view_draw &&
                stage.sw_stage == Shader::SwStage::Vertex &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                NoteMirrorCamera(reinterpret_cast<const float*>(vsharp.base_address));
            }
            // Path tracing's lamps: the light records of the hooked light shaders (view space).
            if (rt_bounce && !rt_second_view && stage.uses_rt_lamps &&
                buffer_index == stage.rt_lamp_buffer &&
                vsharp.GetSize() >= stage.rt_lamp_lights * 64 && vsharp.base_address != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                rt_bounce->NoteLights(reinterpret_cast<const float*>(vsharp.base_address),
                                      stage.rt_lamp_lights, stage.rt_lamp_family_b);
            }
            // Object motion research: the vertex shader buffers of G-buffer draws.
            if (FrameCapture::Active() && gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex &&
                vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                char note[192];
                std::snprintf(note, sizeof(note),
                              "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                              u32(stage.pgm_hash), binding.buffer,
                              (unsigned long long)vsharp.base_address, u32(vsharp.GetSize()),
                              u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
                FrameCapture::Note(note);
            }
            if (FrameCapture::Active() && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, vsharp.base_address,
                                     reinterpret_cast<const void*>(vsharp.base_address),
                                     memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                // The sun pass's lights per material class (measured with the baked light).
                if (rt_baked && buffer_index == 0 && u32(stage.pgm_hash) == RtBaked::SunShader &&
                    memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                    rt_baked->NoteSunTable(reinterpret_cast<const float*>(vsharp.base_address),
                                           size, buffer->Handle(), offset, RtSunScan());
                }
                // The final combine's fog per material class (measured with the baked light).
                if (rt_baked && buffer_index == 0 && u32(stage.pgm_hash) == RtBaked::FogShader &&
                    memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                    rt_baked->NoteFogTable(reinterpret_cast<const float*>(vsharp.base_address),
                                           size, buffer->Handle(), offset);
                }
                vk::Buffer fog_scaled{}; // the combine's fog table scaled (RtBounce::ScaleGameFog)
                if (rt_bounce && !rt_second_view && buffer_index == 0 &&
                    u32(stage.pgm_hash) == RtBaked::FogShader &&
                    memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                    fog_scaled = rt_bounce->NoteFogTable(buffer->Handle(), offset, size);
                }
                if (buffer_index == 0 && u32(stage.pgm_hash) == TonemapShader &&
                    memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                    NoteTonemap(reinterpret_cast<const float*>(vsharp.base_address), size);
                }
                if (buffer_index == 0 && u32(stage.pgm_hash) == BloomShader &&
                    memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                    NoteBloom(reinterpret_cast<const float*>(vsharp.base_address), size);
                }
                if (fog_scaled) {
                    // The combine reads the scaled copy of its fog table, from the copy's start.
                    push_data.AddOffset(binding.buffer, 0);
                    buffer_infos.emplace_back(fog_scaled, 0, size);
                } else {
                    const u64 offset_aligned = Common::AlignDown(offset, alignment);
                    const u64 adjust = offset - offset_aligned;
                    if (adjust % 4 != 0) {
                        LOG_WARNING(Render_Vulkan,
                                    "Buffer binding in shader {:#x} isn't dword aligned",
                                    stage.pgm_hash);
                    }
                    push_data.AddOffset(binding.buffer, adjust);
                    buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                    bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
                    if (desc.is_written) {
                        // Raw storage-buffer writes can also make an aliased cached image stale.
                        texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                    }
                    needs_barrier |=
                        runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                }
            }
        }

        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const AmdGpu::Image& sharp,
                                                                   const Shader::ImageResource& res,
                                                                   u64 hash) {
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2;
    // Two-way set associative: a frame binds a few thousand distinct T#s.
    auto* set = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
    const auto matches = [&](const ImageDescCacheEntry& e) {
        return e.flags == flags && e.sharp == key;
    };
    const bool disabled = BbToggle::Disabled(BbToggle::ImageDescCache);
    ImageDescCacheEntry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Replace the least recently used way that no binding of this call points at.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (slot->pinned == bind_epoch) {
            slot = &image_desc_overflow.emplace_back();
        }
    }
    slot->last_use = ++desc_use_counter;
    auto& entry = *slot;
    if (entry.flags != flags || entry.sharp != key ||
        BbToggle::Disabled(BbToggle::ImageDescCache)) {
        entry.desc = VideoCore::TextureCache::ImageDesc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.view_memo = {};
    }
    return entry;
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper) {
    const bool sun_classes = stage.sw_stage == Shader::SwStage::Fragment &&
                             u32(stage.pgm_hash) == RtBaked::SunShader;
    if (sun_classes && !on_helper && !rt_second_view) {
        rt_camera_class_image = {};
    }
    const u32 first_image_idx = image_infos.size();
    TextureSet* set_slot = nullptr;
    if (!on_helper && BindTexturesFromSet(stage, prepared, first_image_idx, barrier, set_slot)) {
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage.images.size(); ++i) {
            auto& set_write = set_writes[write_index++];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified++;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eSampledImage;
            set_write.pImageInfo = &image_infos[first_image_idx + i];
        }
        BindSamplers(stage, prepared, binding, write_index);
        return;
    }
    image_bindings.clear();
    image_binding_entries.clear();
    image_desc_overflow.clear();
    image_desc_storage.clear();
    ++bind_epoch;
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    bool set_ok = set_slot != nullptr;
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    const bool sample_proxies = !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Proxied();

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        // bbport: a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("BB_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Same as image_desc.NumBindings(stage), without fetching the T# again.
        const u32 num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? static_cast<u32>(tsharp.last_level - tsharp.base_level + 1)
                : 1u;
        const bool proxy_candidate = sample_proxies && num_bindings == 1 &&
                                     !image_desc.needs_native && !image_desc.is_written &&
                                     mip_fallback_mode == Shader::MipStorageFallbackMode::None;

        auto& desc_entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        // BB_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        for (auto i = 0; i < num_bindings; i++) {
            // bbport: a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered.
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                desc_entry.found_generation == texture_cache.RegistryGeneration() &&
                !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
                desc_entry.pinned = bind_epoch;
                auto& [image_id, _] =
                    image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                texture_cache.MarkFound(image_id);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                debug_native(*image);
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                }
                image->binding.is_bound = 1u;
                continue;
            }
            auto& desc = image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            const u64 generation = texture_cache.RegistryGeneration();
            image_id = texture_cache.FindImage(desc);
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                generation == texture_cache.RegistryGeneration() &&
                desc_entry.pinned != bind_epoch) {
                desc_entry.found_generation = generation;
                desc_entry.found_id = image_id;
                desc_entry.found_desc = desc;
                desc_entry.view_memo = {};
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            debug_native(*image);
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < image_bindings.size(); ++binding_index) {
        auto& [image_id, desc_ptr] = image_bindings[binding_index];
        auto* memo_entry = image_binding_entries[binding_index];
        const auto& desc = *desc_ptr;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                auto& rebind_desc = image_desc_storage.emplace_back(desc);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                memo_entry = nullptr;
                set_ok = false;
            }

            bound_images.emplace_back(image_id);
            // RT baked light: the image the sun pass reads its material class from.
            if (binding_index == 0 && sun_classes) {
                rt_sun_class_image = image_id;
                if (!on_helper && !rt_second_view) {
                    rt_camera_class_image = image_id;
                }
            }
            // The finished picture, which the game's scene copy reads (CaptureScene's source).
            if (binding_index == 0 && stage.sw_stage == Shader::SwStage::Fragment &&
                u32(stage.pgm_hash) == RtBounce::SceneCopyShader) {
                rt_scene_source = image_id;
                rt_scene_source_last = image_id;
            }

            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry ? &memo_entry->view_memo : nullptr, !on_helper);
            const auto binding = image.binding;

            // bbport: a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched).
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                !binding.is_target &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (set_ok && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, proxy->view, image.backing,
                                                   desc.view_info.range, true};
                    }
                    ++proxy_samples;
                    continue;
                }
            }
            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                }
            } else {
                if (is_storage) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // bbport: the display pass reads the upscaled frame (scaled presets).
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
            }
            image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (set_ok && binding_index < resolved.size()) {
                resolved[binding_index] = {image_id, *image_view.image_view, image.backing,
                                           desc.view_info.range};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
            }
        }
    }
    if (set_ok && image_bindings.size() == stage.images.size()) {
        // Remember the set: the same T#s resolve the same way while no image is (un)registered.
        set_slot->generation = texture_cache.RegistryGeneration();
        set_slot->scene_generation = scene_targets->Generation();
        set_slot->count = static_cast<u32>(stage.images.size());
        std::copy_n(resolved.begin(), set_slot->count, set_slot->entries.begin());
    } else if (set_slot) {
        set_slot->key = 0;
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& desc = *image_bindings[image_binding_idx].second;
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    BindSamplers(stage, prepared, binding, write_index);
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index) {
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        auto ssharp =
            prepared ? prepared->sampler_sharps[sampler_index] : sampler.GetSharp(stage);
        const auto vk_sampler = texture_cache.GetSampler(
            ssharp, Regs().ta_bc_base, sampler.is_depth, sampler.is_depth ? 0.0f : sampler_lod_bias);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = key.motion_vectors;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    std::memcpy(&sig.depth_control, &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    return sig;
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                                     u32 first_image_idx, bool& barrier, TextureSet*& slot) {
    const u32 count = static_cast<u32>(stage.images.size());
    if (!prepared || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        return false;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            return false;
        }
    }
    u64 key = XXH3_64bits_withSeed(prepared->image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage));
    key |= 1; // 0 marks an empty slot
    auto& set = texture_sets[key % texture_sets.size()];
    slot = &set;
    const u64 generation = texture_cache.RegistryGeneration();
    const bool match = set.key == key && set.stage == &stage && set.count == count &&
                       set.generation == generation &&
                       set.scene_generation == scene_targets->Generation() &&
                       std::equal(set.hashes.begin(), set.hashes.begin() + count,
                                  prepared->image_hashes);
    if (!match) {
        ++texture_set_why[set.key != key ? 0 : set.generation != generation ? 1 : 3];
        ++texture_set_misses;
        set.key = key;
        set.stage = &stage;
        set.count = 0;
        set.generation = ~0ull;
        std::copy_n(prepared->image_hashes, count, set.hashes.begin());
        return false;
    }
    // Every image still has the backing its view belongs to and needs no refresh.
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels, entry.view)
                         : image.scene_proxy && proxies_on) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            set.generation = ~0ull;
            return false;
        }
    }
    ++texture_set_hits;
    slot = nullptr;
    if (stage.sw_stage == Shader::SwStage::Fragment &&
        u32(stage.pgm_hash) == RtBaked::SunShader && set.entries[0].id) {
        rt_sun_class_image = set.entries[0].id;
        if (!rt_second_view) {
            rt_camera_class_image = set.entries[0].id;
        }
    }
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        texture_cache.MarkFound(entry.id);
        auto& image = texture_cache.GetImage(entry.id);
        image.binding.is_bound = 1u;
        bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (entry.proxy) {
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier |= runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                   vk::AccessFlagBits2::eShaderRead, entry.range);
        image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    (void)first_image_idx;
    return true;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    // bbport: RenderStateMemo (see BeginMemo).
    const bool memo_on = !BbToggle::Disabled(BbToggle::RenderStateMemo) && !FrameCapture::Active();
    if (BbStats::enabled && ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        std::printf("Render state memo: %llu hits, %llu misses; texture sets: %llu hits, %llu "
                    "misses\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_misses));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3]);
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
    }
    BeginSignature signature;
    if (memo_on) {
        signature = MakeBeginSignature(pipeline);
        const auto& regs = Regs();
        bool usable = begin_memo.valid && scheduler.IsRenderingWith(begin_memo.state) &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      signature == begin_memo.signature;
        for (const auto id : signature.ids) {
            if (usable && id) {
                const auto& image = texture_cache.GetImage(id);
                usable = !image.binding.is_bound && !image.binding.needs_rebind;
            }
        }
        if (usable) {
            ++begin_memo_hits;
            attachment_feedback_loop = false;
            push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            if (ui_pass.active && UiComposition::SharpUi()) {
                UpdateUiTransform();
            }
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    if (memo_on && !attachment_feedback_loop) {
        // (is_clear of the depth attachment shares its bytes with has_depth.)
        bool clears = state.depth_stencil_attachment.depth_clear ||
                      state.depth_stencil_attachment.stencil_clear;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            clears |= state.color_attachments[i].is_clear != 0;
        }
        if (!clears) {
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), state, push_data.scene_size,
                          target_scale};
        }
    }
    return state;
}

void Rasterizer::UpdateUiTransform() {
    // The UI movie viewport is now 1920x1080 even when the scene is 960x540.
    // A native viewport (or native window-space UI vertices) must not be doubled
    // again. The final display copy still uses the guest render-size coordinates.
    // With Sharp UI the draws of one pass use several viewports (UiComposition::DrawScale).
    const auto& regs = Regs();
    const auto& viewport = regs.viewports[0];
    const bool window_space = regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
                              !regs.viewport_control.yscale_enable;
    target_scale = UiComposition::DrawScale(viewport.xscale * 2, viewport.yscale * 2, window_space,
                                            ui_pass.native_ui, ui_pass.guest.first, ui_pass.guest.second,
                                            ui_pass.output.first, ui_pass.output.second);
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    using VulkanUpscalerTarget = TemporalUpscaler::Target;
    VulkanUpscalerTarget redirect{};
    bool color_redirected = false, depth_redirected = false;
    std::pair<u32, u32> guest_extent{1, 1};
    std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask & 0x7f) >= 5 && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) scene_started = true;
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the
    // same image through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // BB_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the
    // native size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = BbToggle::Disabled(BbToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    std::optional<SceneResolution::Size> pass_size;
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) pass_size = proxy;
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
            if (!scene_targets->Eligible(image) || image.binding.is_bound ||
                image.binding.needs_rebind || desc.view_info.range.base.layer ||
                !same_size(image, desc.view_info.range.base.level)) reduced = false;
            if (debug_pass) {
                why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, scene_targets->Eligible(image),
                                   u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                                   desc.view_info.range.base.level,
                                   desc.view_info.range.base.layer);
            }
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    push_data.scene_size =
        reduced ? SceneResolution::PackScale(scene_targets->Size(), SceneResolution::Guest()) : 0;
    if (BbStats::enabled) {
        BbStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        BbStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (reduced) {
            // The native image is resolved lazily when a shader/copy actually reads it.
        } else if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            color_redirected = upscaler->RedirectColor(image_id, desc.view_info, redirect);
            if (color_redirected) {
                guest_extent = {image->info.size.width, image->info.size.height};
                original_color = {attachment.image_view, attachment.image_layout};
                attachment.image_view = redirect.view;
                attachment.image_layout = redirect.layout;
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        if (!reduced) needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image.usage.depth_target = true;
        if (upscaler->Enabled()) {
            VulkanUpscalerTarget depth_redirect;
            depth_redirected = upscaler->RedirectDepth(image_id, depth_redirect);
            if (depth_redirected) {
                guest_extent = {image.info.size.width, image.info.size.height};
                attachment.image_view = depth_redirect.view;
                attachment.image_layout = depth_redirect.layout;
                redirect = depth_redirect;
            }
        }
    } else {
        state.depth_stencil_attachment = {};
    }

    // bbport: a pass drawn into the upscaler's output-size images (UI, display pass): every
    // attachment must be redirected, viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    ui_pass.active = false;
    if (color_redirected || depth_redirected) {
        u32 color_targets = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            color_targets += state.color_attachments[cb].image_view ? 1 : 0;
        }
        const bool has_depth = bool(db_desc.first);
        if ((color_targets > 0 && !color_redirected) || (has_depth && !depth_redirected) ||
            color_targets > 1) {
            static u32 warned = 0;
            if (warned < 8) {
                ++warned;
                const auto describe = [&](VideoCore::ImageId id) {
                    if (!id) {
                        return std::string{"-"};
                    }
                    const auto& info = texture_cache.GetImage(id).info;
                    return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                       info.size.height, vk::to_string(info.pixel_format));
                };
                std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                            "targets)\n",
                            color_redirected ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                            depth_redirected ? "yes" : "no", describe(db_desc.first).c_str(),
                            state.num_color_attachments);
            }
            if (color_redirected) {
                state.color_attachments[0].image_view = original_color.first;
                state.color_attachments[0].image_layout = original_color.second;
            }
            if (depth_redirected) {
                auto& depth_image = texture_cache.GetImage(db_desc.first);
                state.depth_stencil_attachment.image_view =
                    *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
                state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
            }
        } else {
            state.width = redirect.width;
            state.height = redirect.height;
            ui_pass = {true, redirect.native_ui, guest_extent, {redirect.width, redirect.height}};
            UpdateUiTransform();
        }
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / guest).
        const auto size = scene_targets->Size();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        target_scale = {float(size.width) / float(SceneResolution::Guest().width),
                        float(size.height) / float(SceneResolution::Guest().height)};
        ui_pass.active = false;
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, AmdGpu::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth =
            db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    // bbport: object motion vector attachment of G-buffer pipelines.
    if (key.motion_vectors) {
        object_motion->Attach(state, state.width, state.height);
    }
    return state;
}

// Called at the upscale's trigger dispatch, before the upscale: the scene's HDR picture is
// finished at the render size. The game's scene copy, post and tone mapping follow at the
// output size (SceneTargets' output phase). The RT passes over the finished picture run here,
// on the reduced proxy while the scene is reduced, so the upscaler reconstructs their result.
// At the scene copy draw (the fallback without the upscaler) they would come after the upscale
// and write the proxy behind the reconstructed picture.
void Rasterizer::OnSceneFinished() {
    if (!rt_bounce || !rt_cache->Active() || rt_second_view || !rt_fog_picture) {
        return;
    }
    const auto& s = BbSettings::Get();
    if (!s.rt_path) {
        return;
    }
    if (s.rt_fog && s.rt_reflect) {
        rt_bounce->ApplyFog(rt_fog_picture);
    }
    // The light from the picture, eye adaptation's measure, the sky map and the lamp glow read
    // the picture with the fog over it. The capture ends the frame's record, so it comes after
    // the fog.
    if (RtTuning::LightFromPicture || s.rt_gi_eye || s.rt_reflect) {
        rt_bounce->CaptureScene(rt_fog_picture, camera_motion->Depth(), s.rt_gi_eye);
        rt_picture_captured = true;
    }
    rt_fog_picture = {};
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = CbExtent(0);
    const auto& mrt1_hint = CbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{Regs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{Regs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 Regs().color_buffers[0].Address(),
                                 Regs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = Regs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = Regs().depth_view.slice_start;
    sub_range.extent.layers = Regs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    DrainDrawPipe();
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
    buffer_cache.CloseGpuWrites();
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    DrainDrawPipe();
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
    buffer_cache.CloseGpuWrites();
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    {
        BbStats::Timer timer{BbStats::t_fault_buffer};
        buffer_cache.InvalidateMemory(addr, size, assume_locks);
    }
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks) {
    DrainDrawPipe();
    // bbport: the faulting page and the window around it are unprotected together, one lock
    // hold and one protection change; BB_FAULT_MERGE=0: one after the other, as before.
    static const bool merged = [] {
        const char* env = std::getenv("BB_FAULT_MERGE");
        return !env || env[0] != '0';
    }();
    if (merged) {
        if (!IsMapped(addr, 8)) {
            return false;
        }
        {
            BbStats::Timer timer{BbStats::t_fault_buffer};
            buffer_cache.InvalidateWriteFault(addr, 8, assume_locks);
        }
        texture_cache.InvalidateMemory(addr, 8);
        return true;
    }
    if (!InvalidateMemory(addr, 8, assume_locks)) {
        return false;
    }
    BbStats::Timer timer{BbStats::t_fault_buffer};
    buffer_cache.ExtendWriteFault(addr);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    DrainDrawPipe();
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                                    bool full_water_color) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline, full_water_color);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.CommitWith(instance.IsDepthBoundsSupported(),
                             instance.IsDynamicColorWriteMaskSupported(),
                             instance.IsAttachmentFeedbackLoopLayoutSupported(),
                             [&](auto&& command) { scheduler.Record(std::move(command)); });
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = Regs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            // Keep coverage bounds fixed; scene jitter is applied to clip positions.
            viewport.x = (xoffset - xscale) * target_scale[0];
            viewport.y = (yoffset - yscale) * target_scale[1];
            viewport.width = xscale * 2.0f * target_scale[0];
            viewport.height = yscale * 2.0f * target_scale[1];
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        if (target_scale[0] != 1.0f || target_scale[1] != 1.0f) {
            const auto scale = [](s32 v, float f) { return s32(std::lround(float(v) * f)); };
            const s32 x0 = scale(vp_scsr.top_left_x, target_scale[0]);
            const s32 y0 = scale(vp_scsr.top_left_y, target_scale[1]);
            const s32 x1 = scale(vp_scsr.top_left_x + s32(vp_scsr.GetWidth()), target_scale[0]);
            const s32 y1 = scale(vp_scsr.top_left_y + s32(vp_scsr.GetHeight()), target_scale[1]);
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {u32(std::max(x1 - x0, 0)), u32(std::max(y1 - y0, 0))},
            });
        } else {
            scissors.push_back({
                .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
                .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
            });
        }
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline,
                                          bool full_water_color) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    const auto& masks = pipeline->GetGraphicsKey().write_masks;
    if (full_water_color) {
        // The extra attachment has no guest write mask. Track it so the next draw restores its own.
        auto water_masks = masks;
        water_masks[1] = masks[0];
        dynamic_state.SetColorWriteMasks(water_masks);
    } else {
        dynamic_state.SetColorWriteMasks(masks);
    }
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

bool Rasterizer::SkipSecondView() const {
    // Only while the scene is path traced. With path tracing off (F10, or a map without the RT
    // scene) the water draws with the game's own shader, which reads this view's picture as its
    // reflection.
    if (!rt_cache->Active()) {
        return false;
    }
    const auto& s = BbSettings::Get();
    // The path-traced water surface reads no mirror picture, so it never needs the view.
    return ((RtTuning::WaterViewSkip && RtTuning::WaterMirror) || RtBounce::WaterSurface()) &&
           s.rt_water && s.rt_reflect;
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#if defined(__linux__) || defined(_WIN32)
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

void Rasterizer::ShadowResearchNote(const GraphicsPipeline* pipeline, bool is_indexed,
                                    u32 index_offset) {
    const auto& regs = Regs();
    const auto& depth = texture_cache.GetImage(db_desc.first).info;
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const auto& vp = regs.viewports[0];
    const u32 index_size =
        regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
    const auto [base_vertex, first_instance] =
        GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
    Motion::VertexRange range{base_vertex, regs.num_indices};
    if (is_indexed) {
        range = {};
        const VAddr address =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
        const u64 bytes = u64(regs.num_indices) * index_size;
        if (memory->IsValidGpuMapping(address, 0) &&
            memory->ClampRangeSize(address, bytes) == bytes) {
            const auto* data = reinterpret_cast<const void*>(address);
            const bool restart = regs.enable_primitive_restart != 0;
            range = index_size == 2
                        ? Motion::IndexedRange(
                              std::span(static_cast<const u16*>(data), regs.num_indices),
                              s32(base_vertex), restart)
                        : Motion::IndexedRange(
                              std::span(static_cast<const u32*>(data), regs.num_indices),
                              s32(base_vertex), restart);
        }
    }
    // The scene constants, and every VS buffer size (model constants, skinning palettes).
    VAddr constants = 0;
    u64 constants_hash = 0;
    std::string sizes;
    for (const auto& resource : vs.buffers) {
        if (resource.IsSpecial()) continue;
        const auto buffer = resource.GetSharp(vs);
        sizes += std::format(" {}", buffer.GetSize());
        if (buffer.GetSize() == 864 && memory->IsValidGpuMapping(buffer.base_address, 0) &&
            memory->ClampRangeSize(buffer.base_address, 864) == 864) {
            constants = buffer.base_address;
            constants_hash = XXH3_64bits(reinterpret_cast<const void*>(constants), 864);
        }
    }
    std::string note = std::format(
        "\n  sd {}x{} {} vs {:08x} ps {:08x} prim {} idx {} inst {} indexed {} isz {} restart {} "
        "clipdis {} stages {:08x} vp {:g} {:g} {:g} {:g} {:g} {:g} sc {},{} {}x{} vtx {}+{} cull {} "
        "bufs{} cb {:#x} {:016x}",
        depth.size.width, depth.size.height, vk::to_string(depth.pixel_format),
        u32(vs.pgm_hash), u32(ps ? ps->pgm_hash : 0), u32(regs.primitive_type), regs.num_indices,
        regs.num_instances.NumInstances(), u32(is_indexed), index_size,
        u32(regs.enable_primitive_restart != 0), u32(regs.IsClipDisabled()),
        u32(regs.stage_enable.raw), vp.xscale, vp.xoffset, vp.yscale, vp.yoffset, vp.zscale,
        vp.zoffset, u32(regs.viewport_scissors[0].top_left_x),
        u32(regs.viewport_scissors[0].top_left_y), regs.viewport_scissors[0].GetWidth(), regs.viewport_scissors[0].GetHeight(),
        range.first, range.count, u32(regs.polygon_control.cull_back) |
            (u32(regs.polygon_control.cull_front) << 1) | (u32(regs.polygon_control.front_face) << 2),
        sizes, constants, constants_hash);
    if (constants && std::ranges::find(shadow_research_seen, constants_hash) ==
                         shadow_research_seen.end()) {
        shadow_research_seen.push_back(constants_hash);
        const auto* f = reinterpret_cast<const float*>(constants);
        note += std::format("\n  sd-constants {:016x}:", constants_hash);
        for (u32 i = 0; i < 216; ++i) {
            if (i % 8 == 0) note += std::format("\n    [{:3}]", i);
            note += std::format(" {:12.6g}", f[i]);
        }
    }
    FrameCapture::Note(note.c_str());
}

} // namespace Vulkan

namespace Vulkan {

// bbport: drops draws that cannot change anything: no color target (mask 0 or color
// disabled), no depth/stencil target (both tests off), and no shader stage that writes memory.
// On the PS4 such draws only feed occlusion counters, which this port answers with fixed
// values (EventWrite ZpassDone in liverpool.cpp), so the host GPU would rasterize and shade
// them for nothing. The GPU profile shows them as "pass ... [] depth -". On by default;
// BB_SKIP_EMPTY_DRAWS=0 draws them. With BB_FRAME_STATS=1 each new shader pair that
// qualifies is printed once, skipped or not.
bool Rasterizer::SkipOutputlessDraw(const GraphicsPipeline* pipeline) {
    static const bool skip = [] {
        const char* value = std::getenv("BB_SKIP_EMPTY_DRAWS");
        return !value || value[0] != '0';
    }();
    if ((!skip && !BbStats::enabled) || db_desc.first) {
        return false;
    }
    const auto& key = pipeline->GetGraphicsKey();
    for (u32 cb = 0; cb < u32(std::bit_width(key.mrt_mask)); ++cb) {
        if (cb_descs[cb].first) {
            return false;
        }
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        if (stage->uses_dma) {
            return false;
        }
        for (const auto& buffer : stage->buffers) {
            if (buffer.is_written) {
                return false;
            }
        }
        for (const auto& image : stage->images) {
            if (image.is_written || image.is_atomic) {
                return false;
            }
        }
    }
    if (BbStats::enabled) {
        const auto& regs = Regs();
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const u64 vs_hash = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        const u64 ps_hash = ps ? ps->pgm_hash : 0;
        static std::mutex mutex;
        static std::set<std::pair<u64, u64>> seen;
        std::scoped_lock lock{mutex};
        if (seen.emplace(vs_hash, ps_hash).second) {
            std::printf("Empty draw (%s): vs %016llx ps %016llx, %u indices x %u instances, "
                        "mrt_mask %#x, color mode %u, cb0 %s mask %#x, depth test %u (valid %u), "
                        "stencil %u (valid %u)\n",
                        skip ? "skipped" : "drawn", static_cast<unsigned long long>(vs_hash),
                        static_cast<unsigned long long>(ps_hash), regs.num_indices,
                        regs.num_instances.NumInstances(), u32(key.mrt_mask),
                        u32(regs.color_control.mode), regs.color_buffers[0] ? "set" : "unset",
                        regs.color_target_mask.GetMask(0), u32(regs.depth_control.depth_enable),
                        u32(regs.depth_buffer.DepthValid()),
                        u32(regs.depth_control.stencil_enable),
                        u32(regs.depth_buffer.StencilValid()));
        }
    }
    return skip;
}

void Rasterizer::MarkPass(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto* profiler = GpuProfiler::Get();
    if (!profiler || !scheduler.WillBeginRendering(state)) {
        return;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 6> parts{};
    parts[0] = state.width | u64(state.height) << 32;
    parts[1] = vs.pgm_hash;
    parts[2] = ps ? ps->pgm_hash : 0;
    parts[3] = db_desc.first ? u64(texture_cache.GetImage(db_desc.first).info.pixel_format) : 0;
    // The additional water target has no guest descriptor. Its slot may still name an older pass.
    const auto target_format = [&](u32 cb) {
#ifndef BB_PT_PUBLIC
        if (cb == 1 && pipeline->GetGraphicsKey().num_color_attachments == 1 &&
            ps && ps->pgm_hash == RtBounce::WaterShader) {
            return vk::Format::eR32G32B32A32Sfloat;
        }
#endif
        return cb_descs[cb].first ? texture_cache.GetImage(cb_descs[cb].first).info.pixel_format
                                  : vk::Format::eUndefined;
    };
    for (u32 cb = 0; cb < state.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto format = target_format(cb);
        parts[4 + cb] = format != vk::Format::eUndefined ? u64(format) + 1 : 0;
    }
    const u64 key = XXH3_64bits(parts.data(), sizeof(parts));
    profiler->Mark(key, [&] {
        std::string targets;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            const auto format = target_format(cb);
            targets += format != vk::Format::eUndefined ? vk::to_string(format) : "-";
            targets += ' ';
        }
        return fmt::format("pass {}x{} [{}] depth {} vs {:016x} ps {:016x}", state.width,
                           state.height, targets,
                           db_desc.first ? vk::to_string(
                                               texture_cache.GetImage(db_desc.first).info.pixel_format)
                                         : std::string{"-"},
                           vs.pgm_hash, ps ? ps->pgm_hash : 0);
    });
}

void Rasterizer::NoteFrameStart() {
    BbSampler::StartForCurrentThread("GPU");
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->BeginFrame();
    }
    const u64 frame = BbStats::gpu_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    // BB_BUFFER_STATS=1: how many earlier frames the GPU has not finished when the GPU thread
    // starts a frame — the lag that decides whether guest memory can be read in place.
    static const bool stats = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static std::array<u64, 16> frame_ticks{};
    static std::array<u64, 17> lag_histogram{};
    u32 lag = 0;
    for (u32 back = 1; back < frame_ticks.size() && back < frame; ++back) {
        const u64 tick = frame_ticks[(frame - back) % frame_ticks.size()];
        if (tick && !scheduler.IsFree(tick)) {
            lag = back;
        }
    }
    ++lag_histogram[lag];
    frame_ticks[frame % frame_ticks.size()] = scheduler.CurrentTick();
    if (frame % 600 == 0) {
        std::printf("GPU lag at frame start (frames not finished: count):");
        for (u32 i = 0; i < lag_histogram.size(); ++i) {
            if (lag_histogram[i]) {
                std::printf(" %u:%llu", i, static_cast<unsigned long long>(lag_histogram[i]));
            }
        }
        std::printf("\n");
        lag_histogram = {};
    }
}

} // namespace Vulkan
