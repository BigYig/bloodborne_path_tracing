// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_geometry_cache.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fmt/format.h>

#include "bbport_pt_log.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/host_shaders/rt_geometry_comp.h"
#ifndef BB_PT_PUBLIC
#include "video_core/renderer_vulkan/rt_direct_material.h"
#endif
#include "video_core/renderer_vulkan/rt_mesh_marks.h"
#include "video_core/renderer_vulkan/rt_pose_overlap.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/rt_tree_overlap.h"
#include "video_core/renderer_vulkan/rt_tuning.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {

constexpr u32 BytesPerClip = 16;  // vec4
constexpr u32 BytesPerWorld = 12; // float3, vertex stride of the BLAS input

#ifndef BB_PT_PUBLIC
bool LayoutStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_PT_LAYOUT_STATS");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
#endif

struct ConvertPush {
    std::array<float, 12> clip_to_world;
    u64 source;
    u64 target;
    u64 bounds;
    u64 indices;
    u32 count;
    u32 use_w;
    u32 index_count;
    u32 alpha_select; ///< rt_geometry.comp: bit 31 alpha vertices, components
    u64 attributes;
    u64 alpha_target;
    std::array<float, 4> uv_transform;
};
static_assert(sizeof(ConvertPush) == 128); // the guaranteed push constant size

constexpr u32 BytesPerAttributes = 64; // four vec4 per vertex (RtCapture::attributes_address)
constexpr u32 BytesPerAlphaVertex = 16; // u, v, factor, 0
constexpr u32 BytesPerSurfaceVertex = 8; // u, v
constexpr u32 SurfaceFlag = 0x40000000u; // rt_geometry.comp alpha_select: surface vertices
constexpr u32 SurfacePairs = 0x20000000u; // with SurfaceFlag: two coordinate pairs per vertex
constexpr u32 SurfaceAlphaCoords = 1u;   // surface row flag: coordinates in the alpha vertices
/// Surface row flag of animated alpha parts that belong to a map piece (foliage swaying in the
/// wind, such as ivy and bushes), not a character's hair or cape: light passes through leaves.
constexpr u32 SurfaceLeaf = 2u;

/// Vertex shaders of map pieces and placed props (not characters).
bool MapPieceShader(u64 shader) {
    const u32 vs = u32(shader);
    return vs == 0x9da6aacbu || vs == 0x6a833138u || vs == 0x63220f67u || vs == 0x3eaa5555u;
}
constexpr u32 SurfaceRaw = 0x10000000u;  // with SurfaceFlag | SurfacePairs: both outputs raw
constexpr u32 SurfaceProgram = 0xffffffffu; // surface row layer: the albedo is a program
constexpr u32 ProgramAttr = 1u;          // RtAlbedoProgram::Attr

/// An alpha-tested draw's colour at the alpha test's own coordinates (the same output,
/// components and transform): its surface row can use the alpha vertices.
bool SameCoords(const RtGeometryCache::DrawInfo::Alpha& alpha,
                const RtGeometryCache::DrawInfo::Surface& surface) {
    return (alpha.outputs & 0xffu) == (surface.outputs & 0xffu) &&
           (alpha.select & 0xfu) == (surface.select & 0xfu) &&
           alpha.uv_transform == surface.uv_transform;
}

// rt_geometry.comp Bounds: min xyz, pad, max xyz, pad; then Shape (alpha entries): 8 x s64.
constexpr u32 BoundsWords = 24;
constexpr u32 ShapeWord = 8;
constexpr double ShapeScale = 1e6; // rt_geometry.comp ShapeScale

/// The largest and smallest eigenvalues of a symmetric 3x3 matrix (xx, yy, zz, xy, xz, yz).
std::pair<double, double> EigenRange(double xx, double yy, double zz, double xy, double xz,
                                     double yz) {
    const double q = (xx + yy + zz) / 3.0;
    const double off = xy * xy + xz * xz + yz * yz;
    const double p2 = (xx - q) * (xx - q) + (yy - q) * (yy - q) + (zz - q) * (zz - q) + 2.0 * off;
    if (p2 <= 1e-24) {
        return {q, q};
    }
    const double p = std::sqrt(p2 / 6.0);
    const double a = (xx - q) / p, b = (yy - q) / p, c = (zz - q) / p;
    const double d = xy / p, e = xz / p, f = yz / p;
    const double det = a * (b * c - f * f) - d * (d * c - f * e) + e * (d * f - b * e);
    const double phi = std::acos(std::clamp(det / 2.0, -1.0, 1.0)) / 3.0;
    constexpr double third = 2.0943951023931957; // 2 pi / 3
    return {q + 2.0 * p * std::cos(phi), q + 2.0 * p * std::cos(phi + third)};
}

float FromOrdered(u32 u) {
    return std::bit_cast<float>((u & 0x80000000u) ? u & 0x7fffffffu : ~u);
}

/// A held copy's source for the BB_RT_HELD_BOUNDS lines: frames since its mesh was drawn.
std::string HeldOrigin(u64 culled) {
    return culled ? fmt::format("culled for {} frames", culled)
                  : std::string("an over-budget draw (this frame's pose)");
}

/// One rt_geometry.comp dispatch per push, between barriers: this frame's vertex shader stores
/// before, acceleration structure builds and shader reads after.
void RecordPushes(Scheduler& scheduler, std::vector<ConvertPush> pushes, vk::Pipeline handle,
                  vk::PipelineLayout layout) {
    scheduler.EndRendering();
    scheduler.Record([pushes = std::move(pushes), handle, layout](vk::CommandBuffer cmd) {
        // Also after earlier builds that read the targets (the dynamic geometry is rewritten
        // every frame).
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        for (const auto& push : pushes) {
            cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            cmd.dispatch((std::max(push.count, push.index_count) + 63) / 64, 1, 1);
        }
        // World positions -> acceleration structure builds and shader reads; the clip buffer
        // is written again by this frame's vertex shaders.
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
}

} // namespace

u64 RtGeometryCache::HoldFrames() {
    static const u64 frames = [] {
        const char* env = std::getenv("BB_RT_HOLD_FRAMES");
        const long long v = env ? std::atoll(env) : 0;
        if (v > 0) {
            std::printf("RT cache: BB_RT_HOLD_FRAMES=%lld\n", v);
            return u64(v);
        }
        return u64(300);
    }();
    return frames;
}

bool RtGeometryCache::DrawProbes() {
    static const bool on = [] {
        const char* value = std::getenv("BB_RT_DRAW_PROBES");
        return value && value[0] == '1';
    }();
    return on;
}

RtGeometryCache::RtGeometryCache(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const auto& settings = BbSettings::Get();
    if (!settings.rt_supported || !settings.startup_rt_shadows) {
        return;
    }
    if (!instance.GetPhysicalDevice().getFeatures().vertexPipelineStoresAndAtomics) {
        std::printf("RT cache: vertexPipelineStoresAndAtomics unsupported, off\n");
        return;
    }
    if (!instance.IsBufferInt64AtomicsSupported()) {
        // rt_geometry.comp's shape sums (every ray tracing GPU has them).
        std::printf("RT cache: 64-bit buffer atomics unsupported, off\n");
        return;
    }
    const auto& budget = policy.Limits();
    using Usage = vk::BufferUsageFlagBits;
    const auto build_input = Usage::eAccelerationStructureBuildInputReadOnlyKHR;
    params = RtBuffer::Create(instance, vk::DeviceSize(1 + FrameSlots * ParamsPerFrame) * 32, {},
                              RtBuffer::Memory::Upload);
    clip = RtBuffer::Create(instance, vk::DeviceSize(budget.new_vertices_per_frame) * BytesPerClip,
                            {}, RtBuffer::Memory::Device);
    world = RtBuffer::Create(instance,
                             vk::DeviceSize(WorldRingVertices + AlphaVertices) * BytesPerWorld,
                             build_input, RtBuffer::Memory::Device);
    // After the policy's indices: FrameSlots regions for animated alpha-tested draws.
    index = RtBuffer::Create(instance,
                             (vk::DeviceSize(budget.indices) + FrameSlots * DynamicAlphaIndices) * 4,
                             build_input,
                             RtBuffer::Memory::Upload);
    const auto copies = Usage::eTransferSrc | Usage::eTransferDst;
    bounds = RtBuffer::Create(instance, vk::DeviceSize(budget.entries) * BoundsWords * 4, copies,
                              RtBuffer::Memory::Readback);
    recheck = RtBuffer::Create(instance, vk::DeviceSize(RecheckSlots) * BoundsWords * 4, copies,
                               RtBuffer::Memory::Readback);
    bounds_gpu = RtBuffer::Create(instance, vk::DeviceSize(budget.entries) * BoundsWords * 4,
                                  copies, RtBuffer::Memory::Device);
    recheck_gpu = RtBuffer::Create(instance, vk::DeviceSize(RecheckSlots) * BoundsWords * 4,
                                   copies, RtBuffer::Memory::Device);
    refit_held = RtBuffer::Create(instance, 4 * sizeof(u32), {}, RtBuffer::Memory::Readback);
    if (refit_held) {
        std::memset(refit_held->mapped, 0, 4 * sizeof(u32));
    }
    if (!params || !clip || !world || !index || !bounds || !recheck || !bounds_gpu ||
        !recheck_gpu || !refit_held) {
        std::printf("RT cache: buffer creation failed, off\n");
        params.reset();
        clip.reset();
        world.reset();
        index.reset();
        bounds.reset();
        recheck.reset();
        refit_held.reset();
        return;
    }
    // Animated meshes (optional: without them only static geometry is traced).
    dynamic_world = RtBuffer::Create(instance,
                                     vk::DeviceSize(DynamicVertices + DynamicAlphaVertices) *
                                         BytesPerWorld,
                                     build_input, RtBuffer::Memory::Device);
    dynamic_index = RtBuffer::Create(instance, vk::DeviceSize(FrameSlots) * DynamicIndices * 4,
                                     build_input, RtBuffer::Memory::Upload);
    if (!dynamic_world || !dynamic_index) {
        std::printf("RT cache: dynamic geometry buffers failed, animated meshes are not traced\n");
        dynamic_world.reset();
        dynamic_index.reset();
    } else {
        dynamic_index_mapped = static_cast<u32*>(dynamic_index->mapped);
        // The alpha parts' boxes (the nearest-first plan): without them the parts are admitted
        // in draw order.
        const vk::DeviceSize rows = vk::DeviceSize(FrameSlots) * AlphaBoundsRows * BoundsWords * sizeof(u32);
        alpha_bounds = RtBuffer::Create(instance, rows, copies, RtBuffer::Memory::Readback);
        alpha_bounds_gpu = RtBuffer::Create(instance, rows, copies, RtBuffer::Memory::Device);
        if (!alpha_bounds || !alpha_bounds_gpu) {
            std::printf("RT cache: alpha part bounds buffers failed, animated alpha-tested draws "
                        "are admitted in draw order\n");
            alpha_bounds.reset();
            alpha_bounds_gpu.reset();
        }
    }
    // Held dynamics (optional: without them culled animated meshes leave the TLAS).
    const bool no_held = [] {
        const char* env = std::getenv("BB_RT_NO_HELD");
        return env && std::atoi(env) != 0;
    }();
    if (no_held) {
        std::printf("RT cache: BB_RT_NO_HELD=1: culled animated meshes leave the TLAS\n");
    } else if (dynamic_world) {
        held_world = RtBuffer::Create(instance, vk::DeviceSize(HeldVertices) * BytesPerWorld,
                                      build_input, RtBuffer::Memory::Device);
        held_index = RtBuffer::Create(instance, vk::DeviceSize(FrameSlots) * HeldIndices * 4,
                                      build_input, RtBuffer::Memory::Upload);
        if (!held_world || !held_index) {
            std::printf(
                "RT cache: held geometry buffers failed, culled animated meshes are not traced\n");
            held_world.reset();
            held_index.reset();
        } else {
            held_index_mapped = static_cast<u32*>(held_index->mapped);
        }
        const char* env = std::getenv("BB_RT_HELD_BOUNDS");
        held_bounds_diagnostics = env && std::atoi(env) != 0;
        if (held_index_mapped) {
            const vk::DeviceSize rows = vk::DeviceSize(FrameSlots) * HeldBoundsRows * 8 * 4;
            held_bounds = RtBuffer::Create(instance, rows, copies, RtBuffer::Memory::Readback);
            held_bounds_gpu = RtBuffer::Create(instance, rows, copies, RtBuffer::Memory::Device);
            if (!held_bounds || !held_bounds_gpu) {
                held_bounds.reset();
                held_bounds_gpu.reset();
            }
            if (held_bounds_diagnostics) {
                std::printf("RT held: BB_RT_HELD_BOUNDS=1: %s\n",
                            held_bounds ? "each appended copy's box and longest edge measured"
                                        : "the measure's buffers failed, off");
            }
        }
    }
    // RT alpha test (optional: without it alpha-tested entries are not traced).
    attributes = RtBuffer::Create(instance, vk::DeviceSize(AlphaCaptureVertices) * BytesPerAttributes,
                                  {}, RtBuffer::Memory::Device);
    alpha_vertices = RtBuffer::Create(instance,
                                      vk::DeviceSize(AlphaVertices + DynamicAlphaVertices) *
                                          BytesPerAlphaVertex,
                                      {}, RtBuffer::Memory::Device);
    alpha_table = RtBuffer::Create(
        instance, vk::DeviceSize(1 + budget.entries + FrameSlots * DynamicAlphaDraws) * 16, {},
                                   RtBuffer::Memory::Upload);
    if (!attributes || !alpha_vertices || !alpha_table) {
        std::printf("RT cache: alpha test buffers failed, alpha-tested casters are not traced\n");
        attributes.reset();
        alpha_vertices.reset();
        alpha_table.reset();
    } else {
        alpha_table_mapped = static_cast<u32*>(alpha_table->mapped);
        const u64 header[2] = {index->address, alpha_vertices->address};
        std::memcpy(alpha_table_mapped, header, sizeof(header));
    }
    // Textures at ray hits (optional: without them off-screen hits keep a constant albedo).
    // Rows: the header, two per static entry, two per animated draw and alpha part of each frame
    // slot, their albedo programs (ProgramRow), then the static entries' programs (StaticProgram).
    // Animated draws' coordinates follow the static ones, DynamicPairs pairs per vertex.
    const size_t surface_rows =
        1 + 2 * size_t(budget.entries) +
        size_t(FrameSlots) * (DynamicSurfaceDraws + DynamicAlphaDraws) * (2 + ProgramRows) +
        size_t(StaticPrograms) * ProgramRows;
    surface_vertices = RtBuffer::Create(
        instance,
        vk::DeviceSize(SurfaceVertices + DynamicPairs * (DynamicVertices + DynamicAlphaVertices)) *
            BytesPerSurfaceVertex,
        {}, RtBuffer::Memory::Device);
    surface_table = RtBuffer::Create(instance, vk::DeviceSize(surface_rows) * 16, {},
                                     RtBuffer::Memory::Upload);
    if (!surface_vertices || !surface_table || !attributes) {
        std::printf("RT cache: surface buffers failed, no textures at ray hits\n");
        surface_vertices.reset();
        surface_table.reset();
    } else {
        surface_table_mapped = static_cast<u32*>(surface_table->mapped);
        std::memset(surface_table_mapped, 0, surface_rows * 16);
        const u64 header[2] = {index->address, surface_vertices->address};
        std::memcpy(surface_table_mapped, header, sizeof(header));
    }
    recheck_address = recheck_gpu->address;
    recheck_mapped = static_cast<u32*>(recheck->mapped);
    clip_address = clip->address;
    world_address = world->address;
    index_address = index->address;
    bounds_address = bounds_gpu->address;
    params_mapped = static_cast<u32*>(params->mapped);
    index_mapped = static_cast<u32*>(index->mapped);
    bounds_mapped = static_cast<u32*>(bounds->mapped);
    std::memset(params_mapped, 0, 32);

    const auto device = instance.GetDevice();
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                      .offset = 0,
                                      .size = sizeof(ConvertPush)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(RT_GEOMETRY_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);

    // Fixed for the session: the RtCapture shader variants embed them.
    Shader::RtCapture::params_address = params->address;
    Shader::RtCapture::positions_address = clip_address;
    Shader::RtCapture::attributes_address = attributes ? attributes->address : 0;
    enabled = true;
    std::printf("RT cache: on (world ring %u + alpha %u vertices, %llu indices, %.0f MiB)\n",
                WorldRingVertices, AlphaVertices, (unsigned long long)budget.indices,
                double(u64(WorldRingVertices + AlphaVertices) * BytesPerWorld + budget.indices * 4 +
                       u64(budget.new_vertices_per_frame) * BytesPerClip) / (1 << 20));
}

RtGeometryCache::~RtGeometryCache() {
    if (enabled) {
        scheduler.Finish();
    }
    if (held_bounds || alpha_bounds) {
        // Wait for GPU writes before releasing the mapped readback buffer.
        std::scoped_lock lock{Scheduler::submit_mutex};
        const auto result = instance.GetDevice().waitIdle();
        if (result != vk::Result::eSuccess) {
            std::printf("RT cache: device wait failed at shutdown (%s)\n",
                        vk::to_string(result).c_str());
        }
    }
}

void RtGeometryCache::OnFrameStart() {
    if (!enabled) {
        return;
    }
    RecordConversion();
    frame_roots.clear();
    ReadBounds();
    for (u32 n = 0; n < ShapeLinesPerFrame && !shape_lines.empty(); ++n) {
        std::printf("%s\n", shape_lines.front().c_str());
        shape_lines.pop_front();
        ++shape_logged;
    }
    UpdateAlternatives();
    UpdateGone();
    UpdateSuperseded();
    if (probe_entry >= 0 && frame % ProbeEvery == 0) {
        std::printf("RT probe mesh: frame %llu entry %d drawn %u times, %u more as a twin; last "
                    "cull %u; first drawn as draw #%u of %u, traced %u times, the last after "
                    "draw #%u (%s); depth image %d, the trace's %d\n",
                    (unsigned long long)frame, probe_entry, probe_draws, probe_twin_draws,
                    probe_cull, probe_draw_number, frame_draw_number, traces, trace_draw_number,
                    !probe_draw_number   ? "not drawn"
                    : trace_after_probe ? "the trace saw it"
                                        : "traced before it was drawn",
                    s32(probe_depth_image), s32(trace_depth_image));
    }
    ++frame;
    policy.NextFrame();
    probe_entry = BbSettings::Get().rt_probe_entry.load(std::memory_order_relaxed);
    probe_draws = probe_twin_draws = probe_inside_logged = 0;
    frame_draw_number = probe_draw_number = trace_draw_number = traces = 0;
    trace_after_probe = false;
    probe_depth_image = trace_depth_image = ~0u;
    if (frame % Motion::IndexRangeCache::Unused == 0) {
        index_ranges.Trim(frame);
    }
    if (frame % 64 == 0) {
        policy.TrimStreaks(frame);
    }
    if (frame % 600 == 0) {
        std::erase_if(model_drawn, [&](const auto& m) { return frame - m.second > 600; });
    }

    // Only a load (a loading screen) drops the area. Within one load the set of maps only grows,
    // so its single map is the first one; a neighbour joining makes runtime_current_map 0 while
    // the area's pieces stay cached.
    const u32 loads = __atomic_load_n(&runtime_map_loads, __ATOMIC_ACQUIRE);
    const u32 current_map = __atomic_load_n(&runtime_current_map, __ATOMIC_ACQUIRE);
    if (loads != map_loads) {
        std::printf("RT cache: load %u, map %u -> %u\n", loads, map, current_map);
        map_loads = loads;
        map = runtime_map = current_map;
        Drop("area change");
    } else if (current_map != 0 && current_map != runtime_map) {
        // Taken once, when the game names another map; where the camera stands (below) may
        // then overrule it. Compared with runtime_map, not `map`, so an overruling is not
        // taken back the next frame.
        if (map != current_map) {
            std::printf("RT cache: map %u -> %u (same load)\n", map, current_map);
        }
        map = runtime_map = current_map;
    } else if (current_map == 0 && map != 0 && !neighbour_logged) {
        std::printf("RT cache: a neighbour joined map %u, kept\n", map);
        neighbour_logged = true;
    }
    if (current_map != 0) {
        neighbour_logged = false;
    }
    active = BbSettings::Get().rt_shadows.load(std::memory_order_relaxed) &&
             !BbToggle::Disabled(BbToggle::RtShadows);
    // The loaded maps' moving objects (doors, gates: RtMovableObjects): a new table re-sorts
    // the entries. Pumped whether or not `active`: a pause stops tracing, and emptying the
    // table then would recapture every door at each pause.
    if (movables.Pump(RtTuning::MovableObjects)) {
        SortMovables();
    }
    // The area follows where the camera stands (RtStandingMap): the load's single map is only
    // the first guess. Asked every 10 frames while draws supply the camera (not through a
    // loading screen, where the camera is still the last place's), and taken after 3 answers
    // alike. The cache is not dropped: only a load does that.
    standing.Pump();
    if (frame % 10 == 0 && camera_frame + 2 >= frame) {
        const u32 stands =
            standing.At({last_camera[3], last_camera[7], last_camera[11]}, map);
        if (stands != 0 && stands != map) {
            standing_votes = stands == standing_candidate ? standing_votes + 1 : 1;
            standing_candidate = stands;
            if (standing_votes >= 3) {
                std::printf("RT cache: the camera stands in map %u (its objects lie round it), "
                            "not %u: the area follows\n",
                            stands, map);
                map = stands;
                standing_votes = 0;
            }
        } else {
            standing_votes = 0;
        }
        // A load that kept this map in memory did not open its files: the readers of the
        // maps' files (placed lights, doors, effects' spots) would otherwise forget it.
        if (stands != 0 && stands == map) {
            runtime_hold_map(map);
        }
    }
    // Every frame: per-area settings are keyed by the area and its time of day together.
    if (const int time = map != 0 ? runtime_map_light_set(map) : -1; time != map_time) {
        std::printf("RT cache: area %u, time of day %d (the light set the game opened)\n", map,
                    time);
        map_time = time;
    }
    ReleaseCooled();
    if (active) {
        EvictStale();
    }

    const u32 slot = u32(frame % FrameSlots);
    if (params_ticks[slot]) {
        scheduler.Wait(params_ticks[slot]);
        params_ticks[slot] = 0;
    }
    if (dynamic_ticks[slot]) {
        scheduler.Wait(dynamic_ticks[slot]);
        dynamic_ticks[slot] = 0;
    }
    ReadHeldBounds(slot);
    ReadAlphaBounds(slot);
    params_peak = std::max(params_peak, params_used);
    params_frames_over += params_used > StaticParamsPerFrame ? 1 : 0;
    params_used = 0;
    clip_used = 0;
    attr_used = 0;
#ifndef BB_PT_PUBLIC
    retry_alpha = BbSettings::Get().rt_debug_retry_alpha.load(std::memory_order_relaxed);
    if (!alpha_retry_pending.empty()) {
        if (!retry_alpha) {
            alpha_retry_cancelled += alpha_retry_pending.size();
            alpha_retry_pending.clear();
        } else {
            std::erase_if(alpha_retry_pending, [&](const auto& pending) {
                const auto& attempt = pending.second;
                if (frame - attempt.last <= AlphaRetryFrames) {
                    return false;
                }
                ++(attempt.first == attempt.last ? alpha_retry_unseen : alpha_retry_expired);
                return true;
            });
        }
    }
#endif
    // Animated draws are converted at the trace point; any not converted last frame are dropped.
    dynamic_captures.clear();
    dynamic_vertices = 0;
    dynamic_indices = 0;
    live_pose_spans.clear();
    live_pose_draws.swap(previous_live_pose_draws);
    live_pose_draws.clear();
    dynamic_topology = 0;
#ifndef BB_PT_PUBLIC
    if (LayoutStatsEnabled()) {
        layout_stats.draws.clear();
    }
#endif
    dynamic_alpha_parts.clear();
    dynamic_alpha_vertices = 0;
    dynamic_alpha_indices = 0;
    dynamic_surfaces = 0;
    frame_skips.clear();
    refit_captures.clear();
    refits_ready.clear();
    refit_triangles = 0;
    rechecks_this_frame = 0;
    window_rechecks_this_frame = 0;
    window_recheck_slots_full = false;
    gpu_checks_this_frame = 0;
    last_valid = false;
    PlanLiveAlpha();
    Report();
}

void RtGeometryCache::RecordConversion() {
    if (captures.empty()) {
        return;
    }
    std::vector<ConvertPush> pushes;
    pushes.reserve(captures.size());
    // The rows the atomics accumulate into: initialised by the CPU in the host buffers, in to
    // the device twins, back out once converted (bounds_gpu).
    std::vector<vk::BufferCopy> bound_rows, recheck_rows;
    auto entries = policy.Entries();
    const u64 tick = scheduler.CurrentTick();
    for (const auto& capture : captures) {
        auto& entry = entries[capture.entry];
        const u64 source = clip_address + u64(capture.store_base) * BytesPerClip;
        const u64 indices = index_address + entry.index_offset * 4;
        const u32 use_w = capture.use_w ? 1u : 0u;
        if (capture.recheck != NoRecheck) {
            // Bounds only, into the re-check slot: the entry's positions stay as they are.
            pushes.push_back({capture.clip_to_world, source, 0,
                              recheck_address + u64(capture.recheck) * BoundsWords * 4, indices,
                              0, use_w | (capture.depth_check ? 4u : 0u), entry.indices, 0, 0, 0,
                              capture.uv_transform});
            rechecks_pending.push_back({capture.entry, entry.serial, capture.recheck, tick});
            const u64 row = u64(capture.recheck) * BoundsWords * 4;
            recheck_rows.push_back({row, row, BoundsWords * 4});
            continue;
        }
        ConvertPush push{capture.clip_to_world, source,
                         world_address + entry.vertex_offset * BytesPerWorld,
                         bounds_address + u64(capture.entry) * BoundsWords * 4, indices,
                         entry.vertices, use_w, entry.indices};
        if (capture.attr_base != NoAttributes) {
            push.alpha_select = 0x80000000u | capture.alpha_select;
            push.attributes = attributes->address + u64(capture.attr_base) * BytesPerAttributes;
            push.alpha_target =
                (capture.alpha_select & SurfaceFlag)
                    ? surface_vertices->address + capture.surface_offset * BytesPerSurfaceVertex
                    : alpha_vertices->address + entry.alpha_vertex_offset * BytesPerAlphaVertex;
            push.uv_transform = capture.uv_transform;
        }
        pushes.push_back(push);
        bounds_pending.push_back({capture.entry, entry.serial, tick});
        const u64 row = u64(capture.entry) * BoundsWords * 4;
        bound_rows.push_back({row, row, BoundsWords * 4});
        entry.ready = true;
    }
    captures.clear();
    if (RtCpuProfile::Get().Enabled()) {
        u32 new_count = 0, recheck_count = 0;
        u64 new_threads = 0, recheck_threads = 0;
        for (const auto& push : pushes) {
            const u64 threads = std::max(push.count, push.index_count);
            push.target ? (++new_count, new_threads += threads)
                        : (++recheck_count, recheck_threads += threads);
        }
        RtCpuProfile::Get().NoteConversion(new_count, new_threads, recheck_count, recheck_threads);
    }
    const RtProfileScope profile{"RT clip->world conversion"};
    scheduler.EndRendering();
    const auto copy_rows = [](vk::CommandBuffer cmd, vk::Buffer from, vk::Buffer to,
                              const std::vector<vk::BufferCopy>& rows) {
        if (!rows.empty()) {
            cmd.copyBuffer(from, to, rows);
        }
    };
    scheduler.Record([bounds = bounds->buffer, bounds_gpu = bounds_gpu->buffer,
                      recheck = recheck->buffer, recheck_gpu = recheck_gpu->buffer, bound_rows,
                      recheck_rows, copy_rows](vk::CommandBuffer cmd) {
        // Last frame's copy-out read these rows' neighbours; the conversion's atomics follow.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        copy_rows(cmd, bounds, bounds_gpu, bound_rows);
        copy_rows(cmd, recheck, recheck_gpu, recheck_rows);
        const vk::MemoryBarrier2 in{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &in});
    });
    RecordPushes(scheduler, std::move(pushes), *pipeline, *pipeline_layout);
    scheduler.Record([bounds = bounds->buffer, bounds_gpu = bounds_gpu->buffer,
                      recheck = recheck->buffer, recheck_gpu = recheck_gpu->buffer,
                      bound_rows = std::move(bound_rows), recheck_rows = std::move(recheck_rows),
                      copy_rows](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 out{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &out});
        copy_rows(cmd, bounds_gpu, bounds, bound_rows);
        copy_rows(cmd, recheck_gpu, recheck, recheck_rows);
        // The CPU reads the host rows once this submission is done (ReadBounds, by tick).
        const vk::MemoryBarrier2 host{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    });
}

#ifndef BB_PT_PUBLIC
void RtGeometryCache::RecordLayoutStats(bool refit_enabled, bool update) {
    auto& stats = layout_stats;
    if (stats.map != map || stats.loads != map_loads || stats.time != map_time) {
        // A load or light-set change ends the comparison window. The acceleration structure
        // can still have a live build across changes that do not drop the geometry cache.
        stats.map = map;
        stats.loads = map_loads;
        stats.time = map_time;
        stats.previous_frame = 0;
        stats.records = stats.updates = stats.refresh = stats.refit_off = stats.no_prior = 0;
        stats.counts = stats.topology = stats.unordered = stats.unordered_with_key = 0;
    }
    if (!dynamic_vertices) {
        stats.previous_vertices = stats.previous_indices = 0;
        stats.previous_frame = 0;
        return;
    }
    // Sorting keeps duplicate draw fingerprints in the comparison.
    std::ranges::sort(stats.draws);
    if (stats.records++ == 0) {
        stats.first_frame = frame;
    }
    const bool same_counts =
        dynamic_vertices == stats.previous_vertices && dynamic_indices == stats.previous_indices;
    const bool refresh_due = dynamic_updates >= DynamicUpdatesAtMost;
    if (update && same_counts) {
        ++stats.updates;
    } else if (!refit_enabled) {
        ++stats.refit_off;
    } else if (!stats.previous_vertices) {
        ++stats.no_prior;
    } else if (!same_counts) {
        ++stats.counts;
    } else if (refresh_due && dynamic_topology == dynamic_recorded_topology) {
        ++stats.refresh;
    } else {
        ++stats.topology;
        if (!refresh_due && refit_held && stats.previous_frame && stats.previous_frame + 1 == frame &&
            std::ranges::equal(stats.draws, stats.previous_draws, [](const auto& a, const auto& b) {
                return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
            })) {
            // An unordered match bounds possible savings. Stable ownership and coherent surface
            // rows would still have to be proven before reordering any input to the BLAS.
            ++stats.unordered;
            stats.unordered_with_key += stats.draws == stats.previous_draws;
        }
    }
    stats.draws.swap(stats.previous_draws);
    stats.previous_vertices = dynamic_vertices;
    stats.previous_indices = dynamic_indices;
    stats.previous_frame = frame;
    if (stats.records == 300) {
        std::printf("RT layout stats: map %u time %d frames %llu-%llu opaque %u updates %u "
                    "builds %u (refresh %u, refit off %u, no prior %u, counts %u, other %u); "
                    "unordered candidates %u, with stable draw key %u\n",
                    map, map_time, static_cast<unsigned long long>(stats.first_frame),
                    static_cast<unsigned long long>(frame), stats.records, stats.updates,
                    stats.records - stats.updates, stats.refresh, stats.refit_off, stats.no_prior,
                    stats.counts, stats.topology, stats.unordered, stats.unordered_with_key);
        stats.records = stats.updates = stats.refresh = stats.refit_off = stats.no_prior = 0;
        stats.counts = stats.topology = stats.unordered = stats.unordered_with_key = 0;
    }
}
#endif

RtDynamicGeometry RtGeometryCache::RecordDynamic() {
    if (dynamic_captures.empty() && refit_captures.empty() && held.empty()) {
#ifndef BB_PT_PUBLIC
        if (LayoutStatsEnabled()) {
            RecordLayoutStats(false, false);
        }
#endif
        return {};
    }
    // The index arena and table regions of this slot were last read FrameSlots frames ago
    // (OnFrameStart waited for dynamic_ticks[slot]).
    std::vector<ConvertPush> pushes;
    pushes.reserve(dynamic_captures.size() + refit_captures.size());
    // Swaying entries: new world positions over the old ones (no bounds, no alpha vertices:
    // texture coordinates do not move).
    const auto entries = policy.Entries();
    for (const auto& refit : refit_captures) {
        const auto& entry = entries[refit.entry];
        // Bit 1: a refit (rt_geometry.comp keeps last frame's position for a non-finite one).
        pushes.push_back({refit.clip_to_world, clip_address + u64(refit.store_base) * BytesPerClip,
                          world_address + entry.vertex_offset * BytesPerWorld,
                          refit_held->address, 0, entry.vertices,
                          (refit.use_w ? 1u : 0u) | 2u, 0});
        refits_ready.push_back(refit.entry);
        ++refit_count;
        refit_total += entry.indices / 3;
    }
    refit_captures.clear();
    const u32 slot = u32(frame % FrameSlots);
    const u64 alpha_index_base = policy.Limits().indices + u64(slot) * DynamicAlphaIndices;
    // The alpha parts' boxes (ReadAlphaBounds, the nearest-first plan): empty rows for this
    // slot's parts, in to the device twin for the conversion's atomics, out again after it.
    const bool measure_alpha = alpha_bounds && alpha_bounds_gpu && !dynamic_alpha_parts.empty();
    auto& measured_trees = tree_measures[slot];
    const size_t alpha_parts = dynamic_alpha_parts.size();
    // Readback contains only the frame that just came out of the ring. Keep samples
    // whose equivalent batch actually made it into this frame's dynamic alpha BLAS.
    std::erase_if(tree_samples, [&](const auto& sample) {
        return std::ranges::none_of(dynamic_alpha_parts, [&](const auto& part) {
            return part.tree_batch && *part.tree_batch == sample.measure.batch &&
                   part.vertex_count / part.tree_batch->instances == sample.measure.vertices &&
                   part.index_count / part.tree_batch->instances / 3 == sample.measure.triangles;
        });
    });
    // The same meshes as the last frame recorded: their BLAS is updated in place, their
    // positions written as a refit's (bit 1 of use_w; the counters are the refits').
    static const bool dynamic_refit = [] {
        const char* env = std::getenv("BB_RT_DYNAMIC_REFIT");
        return !env || std::atoi(env) != 0;
    }();
    const bool dynamic_update = dynamic_refit && refit_held && dynamic_vertices &&
                                dynamic_topology == dynamic_recorded_topology &&
                                dynamic_updates < DynamicUpdatesAtMost;
#ifndef BB_PT_PUBLIC
    if (LayoutStatsEnabled()) {
        RecordLayoutStats(dynamic_refit, dynamic_update);
    }
#endif
    dynamic_updates = dynamic_update ? dynamic_updates + 1 : 0;
    dynamic_recorded_topology = dynamic_vertices ? dynamic_topology : 0;
    tree_match_frame = frame;
    for (const auto& capture : dynamic_captures) {
        if (capture.held_only) {
            // Over-budget draw: only its held copy is converted (traced from the held BLAS).
            pushes.push_back({capture.clip_to_world,
                              clip_address + u64(capture.store_base) * BytesPerClip,
                              held_world->address + u64(capture.held_target) * BytesPerWorld, 0,
                              0, capture.count, capture.use_w ? 1u : 0u, 0});
            continue;
        }
        // No bounds (index_count 0): the dynamic BLAS is built or updated every frame anyway.
        ConvertPush push{capture.clip_to_world, clip_address + u64(capture.store_base) * BytesPerClip,
                         dynamic_world->address + u64(capture.target) * BytesPerWorld, 0, 0,
                         capture.count, capture.use_w ? 1u : 0u, 0};
        if (capture.attr_base != NoAttributes) {
            push.alpha_select = 0x80000000u | capture.alpha_select;
            push.attributes = attributes->address + u64(capture.attr_base) * BytesPerAttributes;
            push.alpha_target =
                (capture.alpha_select & SurfaceFlag)
                    ? surface_vertices->address + u64(capture.alpha_target) * BytesPerSurfaceVertex
                    : alpha_vertices->address + u64(capture.alpha_target) * BytesPerAlphaVertex;
            push.uv_transform = capture.uv_transform;
        }
        if (dynamic_update && capture.alpha_part == ~0u) {
            push.use_w |= 2u;
            push.bounds = refit_held->address;
        }
        if (measure_alpha && capture.alpha_part != ~0u) {
            // One invocation per index measures the part's box (rt_geometry.comp Bounds).
            const auto& part = dynamic_alpha_parts[capture.alpha_part];
            push.bounds = alpha_bounds_gpu->address +
                          (vk::DeviceSize(slot) * AlphaBoundsRows + capture.alpha_part) *
                              BoundsWords * sizeof(u32);
            push.indices = index_address + (alpha_index_base + part.index_base) * 4;
            push.index_count = part.index_count;
            if (part.tree_batch) {
                const u32 instances = part.tree_batch->instances;
                const u32 count = part.index_count / instances;
                for (u32 i = 0; i < instances && measured_trees.size() < TreeBoundsRows; ++i) {
                    // Rebased indices keep draw-local vertex offsets, so the clip source
                    // stays at the draw base even when reading a single instance's span.
                    const u32 row = u32(alpha_parts + measured_trees.size());
                    const size_t arena_row = size_t(slot) * AlphaBoundsRows + row;
                    pushes.push_back({.clip_to_world = push.clip_to_world,
                                      .source = push.source,
                                      .target = 0,
                                      .bounds = alpha_bounds_gpu->address + arena_row * BoundsWords * sizeof(u32),
                                      .indices = push.indices + u64(i) * count * 4,
                                      .count = 0,
                                      .use_w = push.use_w,
                                      .index_count = count,
                                      .alpha_select = 0,
                                      .attributes = 0,
                                      .alpha_target = 0,
                                      .uv_transform = {}});
                    measured_trees.push_back(
                        {*part.tree_batch, count / 3, part.vertex_count / instances, row, frame});
                }
            }
        }
        pushes.push_back(push);
        if (capture.held_target != ~0u) {
            // Held dynamics: the same vertices again, over the mesh's held slot.
            pushes.push_back({capture.clip_to_world,
                              clip_address + u64(capture.store_base) * BytesPerClip,
                              held_world->address + u64(capture.held_target) * BytesPerWorld, 0, 0,
                              capture.count, capture.use_w ? 1u : 0u, 0});
        }
    }
    dynamic_captures.clear();
    if (!pushes.empty()) {
        const RtProfileScope profile{"RT dynamic conversion"};
        const size_t bounds_count = alpha_parts + measured_trees.size();
        if (measure_alpha) {
            u32* rows = static_cast<u32*>(alpha_bounds->mapped) +
                        size_t(slot) * AlphaBoundsRows * BoundsWords;
            // The primary alpha push also writes Shape sums after its box.
            std::fill_n(rows, bounds_count * BoundsWords, 0u);
            for (size_t row = 0; row < bounds_count; ++row) {
                u32* box = rows + row * BoundsWords;
                box[0] = box[1] = box[2] = 0xffffffffu; // min high, max low: empty
            }
            RecordAlphaBoundsCopy(slot, bounds_count, true);
        }
        RecordPushes(scheduler, std::move(pushes), *pipeline, *pipeline_layout);
        if (measure_alpha) {
            RecordAlphaBoundsCopy(slot, bounds_count, false);
        }
    }
    dynamic_ticks[slot] = scheduler.CurrentTick();
    RtDynamicGeometry geometry{};
    if (dynamic_vertices) {
        geometry.vertices = dynamic_world->address;
        geometry.indices = dynamic_index->address + u64(slot) * DynamicIndices * 4;
        geometry.vertex_count = dynamic_vertices;
        geometry.index_count = dynamic_indices;
        geometry.update = dynamic_update;
    }
    for (const auto& part : dynamic_alpha_parts) {
        geometry.alpha_parts[geometry.alpha_count++] = {
            dynamic_world->address + u64(DynamicVertices + part.vertex_base) * BytesPerWorld,
            index_address + (alpha_index_base + part.index_base) * 4, part.vertex_count,
            part.index_count};
    }
    geometry.alpha_custom_index = policy.Limits().entries + slot * DynamicAlphaDraws;
    geometry.surface_row = 1 + 2 * (policy.Limits().entries + slot * DynamicSurfaceDraws);
    geometry.surface_rows = dynamic_vertices ? dynamic_surfaces : 0;
    // Held dynamics: meshes not drawn this frame are appended at their last pose; a copy not
    // drawn for HoldFrames goes (a despawned enemy's shadow must not stay). The ring slot's
    // region was last read FrameSlots frames ago, like the dynamic indices above.
    if (held_index_mapped) {
        u32* out = held_index_mapped + size_t(slot) * HeldIndices;
        u32 held_count = 0;
        std::vector<ConvertPush> measures; // BB_RT_HELD_BOUNDS
        auto& measured = held_measures[slot];
        const auto queue_bounds = [&](u64 vertices, u64 indices, u32 count) {
            const u32 local_row = u32(measures.size());
            const size_t row = size_t(slot) * HeldBoundsRows + local_row;
            u32* box = static_cast<u32*>(held_bounds->mapped) + row * 8;
            box[0] = box[1] = box[2] = 0xffffffffu;
            box[3] = box[4] = box[5] = box[6] = box[7] = 0;
            measures.push_back({{}, vertices, 0, held_bounds_gpu->address + row * 32,
                                indices, 0, 8u, count, 0, 0, 0, {}});
            return local_row;
        };
        const auto queue_live_bounds = [&] {
            if (measured.live_count || live_pose_spans.empty() ||
                measures.size() + 1 >= HeldBoundsRows) {
                return;
            }
            // Share live rows across all held comparisons, leaving room for held instances.
            measured.live_first = u32(measures.size());
            const u32 room = std::min(HeldBoundsRows / 2, HeldBoundsRows - measured.live_first - 1);
            measured.live_count = std::min(u32(live_pose_spans.size()), room);
            for (u32 i = 0; i < measured.live_count; ++i) {
                const auto span = live_pose_spans[i];
                queue_bounds(dynamic_world->address,
                             geometry.indices + u64(span.first) * 4, span.count);
            }
        };
        const u64 held_index_base = held_index->address + u64(slot) * HeldIndices * 4;
        for (auto it = held.begin(); it != held.end();) {
            auto& h = it->second;
            // Removed, not culled (StillCameraMove): its character drawn without it, or the
            // camera unmoved since its last draw.
            const bool missing = h.last_seen != frame;
            const bool root_drawn =
                h.root && std::ranges::find(frame_roots, h.root) != frame_roots.end();
            bool camera_still = false;
            if (last_valid && frame - h.last_seen >= RemovedAfter) {
                const float dx = last_camera[3] - h.camera[3], dy = last_camera[7] - h.camera[7],
                            dz = last_camera[11] - h.camera[11];
                float largest = 0.0f, change = 0.0f;
                for (int i = 20; i < 36; ++i) {
                    largest = std::max(largest, std::abs(last_camera[i]));
                    change = std::max(change, std::abs(last_camera[i] - h.camera[i]));
                }
                camera_still = dx * dx + dy * dy + dz * dz <= StillCameraMove * StillCameraMove &&
                               change <= StillCameraTurn * largest;
            }
            const bool removed = missing && (root_drawn || camera_still);
            if (removed) {
                if (held_removed_logged < 50) {
                    ++held_removed_logged;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT held: frame %llu: copy dropped (%s): vs %08x ps %08x, %u "
                                    "vertices, not drawn for %llu frames\n",
                                    (unsigned long long)frame,
                                    root_drawn ? "its character drawn without it"
                                               : "not drawn while the camera stood still",
                                    h.shader, h.pixel_shader, h.vertex_count,
                                    (unsigned long long)(frame - h.last_seen));
                    }
                }
            }
            if (removed || frame - h.last_drawn > HoldFrames()) {
                held_space.Free(h.vertex_base, h.vertex_count);
                held_index_total -= u32(h.indices.size());
                it = held.erase(it);
                continue;
            }
            // Appended unless the mesh is in this frame's dynamic BLAS (it would double): a
            // culled mesh, or an over-budget draw whose slot this frame's conversion refreshed.
            if (h.last_dynamic != frame && held_count + h.indices.size() <= HeldIndices) {
                const bool stale_pose = missing && h.last_drawn != frame;
                const u32 first = held_count;
                const u32 instances = std::max(1u, h.pose_instances);
                const u32 count = u32(h.indices.size()) / instances;
                const bool check_poses = stale_pose && held_bounds && h.pose_instances &&
                                         !live_pose_spans.empty();
                // A replacement can enter view later than the stored pose went missing.
                // Check again once when new live geometry arrives, after prior results are ready.
                if (check_poses && h.poses_checked == instances && !h.overlap_retried &&
                    last_live_pose_arrival > h.last_overlap_check &&
                    frame - h.last_overlap_check >= PoseRetryCooldown &&
                    std::ranges::count(h.overlapping_poses, true) != instances) {
                    h.poses_checked = 0;
                    h.overlap_retried = true;
                }
                for (u32 pose = 0; pose < instances; ++pose) {
                    if (stale_pose && pose < h.overlapping_poses.size() &&
                        h.overlapping_poses[pose]) {
                        if (pose == h.poses_checked) {
                            ++h.poses_checked;
                        }
                        continue;
                    }
                    if (check_poses && pose == h.poses_checked && measures.size() < HeldBoundsRows) {
                        queue_live_bounds();
                        if (measured.live_count) {
                            const u32 row = queue_bounds(held_world->address,
                                                        held_index_base + u64(held_count) * 4,
                                                        count);
                            measured.poses.push_back({it->first, h.last_drawn, pose, row});
                            ++h.poses_checked;
                            h.last_overlap_check = frame;
                        }
                    }
                    std::memcpy(out + held_count, h.indices.data() + size_t(pose) * count,
                                size_t(count) * 4);
                    held_count += count;
                }
                if (held_bounds && held_bounds_diagnostics && first != held_count &&
                    measures.size() < HeldBoundsRows) {
                    const u32 row = queue_bounds(held_world->address,
                                                held_index_base + u64(first) * 4,
                                                held_count - first);
                    measured.diagnostics.push_back({frame, frame - h.last_drawn, h.shader,
                                                    h.pixel_shader, h.vertex_count,
                                                    (held_count - first) / 3, row});
                }
            }
            ++it;
        }
        if (held_count >= 3) {
            geometry.held_vertices = held_world->address;
            geometry.held_indices = held_index->address + u64(slot) * HeldIndices * 4;
            geometry.held_index_count = held_count;
            held_appended += held_count / 3;
        }
        if (!measures.empty()) {
            // After this frame's conversion (its barrier). The rows go in to the device twin,
            // the atomics run there, and back out; ReadHeldBounds waits for this tick.
            const RtProfileScope profile{"RT held bounds"};
            const vk::DeviceSize first = vk::DeviceSize(slot) * HeldBoundsRows * 32;
            const vk::BufferCopy rows{first, first, measures.size() * 32};
            scheduler.EndRendering();
            scheduler.Record([host = held_bounds->buffer, device = held_bounds_gpu->buffer,
                              rows](vk::CommandBuffer cmd) {
                const vk::MemoryBarrier2 before{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer |
                                    vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferRead |
                                     vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
                cmd.copyBuffer(host, device, rows);
                const vk::MemoryBarrier2 in{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask =
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                };
                cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &in});
            });
            RecordPushes(scheduler, std::move(measures), *pipeline, *pipeline_layout);
            scheduler.Record([host = held_bounds->buffer, device = held_bounds_gpu->buffer,
                              rows](vk::CommandBuffer cmd) {
                const vk::MemoryBarrier2 out{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                };
                cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &out});
                cmd.copyBuffer(device, host, rows);
                const vk::MemoryBarrier2 read{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                    .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                };
                cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &read});
            });
            dynamic_ticks[slot] = scheduler.CurrentTick();
        }
    }
    return geometry;
}

void RtGeometryCache::ReadHeldBounds(u32 slot) {
    auto& measured = held_measures[slot];
    if (!held_bounds || (measured.diagnostics.empty() && measured.poses.empty())) {
        return;
    }
    const u32* rows = static_cast<const u32*>(held_bounds->mapped) + size_t(slot) * HeldBoundsRows * 8;
    const auto read_pose = [&](u32 row) {
        const u32* box = rows + size_t(row) * 8;
        return std::array{FromOrdered(box[0]), FromOrdered(box[1]), FromOrdered(box[2]),
                          FromOrdered(box[4]), FromOrdered(box[5]), FromOrdered(box[6])};
    };
    std::array<std::array<float, 6>, HeldBoundsRows> live;
    for (u32 i = 0; i < measured.live_count; ++i) {
        live[i] = read_pose(measured.live_first + i);
    }
    for (const auto& pose : measured.poses) {
        const auto it = held.find(pose.mesh);
        if (it == held.end()) {
            continue;
        }
        auto& h = it->second;
        // A draw can reappear before this ring slot is ready, including over-budget draws.
        if (h.last_drawn != pose.last_drawn || h.last_seen > pose.last_drawn ||
            pose.instance >= h.pose_instances) {
            continue;
        }
        const auto box = read_pose(pose.row);
        if (std::none_of(live.begin(), live.begin() + measured.live_count,
                         [&](const auto& current) { return Rt::SamePoseRegion(box, current); })) {
            continue;
        }
        h.overlapping_poses.resize(h.pose_instances);
        h.overlapping_poses[pose.instance] = true;
    }
    measured.poses.clear();
    measured.live_count = 0;
    for (const auto& copy : measured.diagnostics) {
        const u32* box = rows + size_t(copy.row) * 8;
        std::array<float, 6> b{};
        float widest = 0.0f;
        for (int i = 0; i < 3; ++i) {
            b[i] = FromOrdered(box[i]);
            b[3 + i] = FromOrdered(box[4 + i]);
            widest = std::max(widest, b[3 + i] - b[i]);
        }
        const float edge = box[7] ? FromOrdered(box[7]) : 0.0f;
        const u32 long_triangles = box[3];
        ++held_measured;
        held_wide += widest > HeldWideCopy ? 1 : 0;
        held_long_copies += long_triangles ? 1 : 0;
        held_long_triangles += long_triangles;
        // Not <=: a NaN or infinite measure is the widest/longest.
        if (!(widest <= held_widest.value)) {
            held_widest = {widest, copy, b};
        }
        if (!(edge <= held_longest.value)) {
            held_longest = {edge, copy, b};
        }
        if ((widest > HeldWideCopy || long_triangles) && held_big_logged < 8) {
            ++held_big_logged;
            std::printf("RT held bounds: frame %llu: vs %08x ps %08x, %u vertices, %u triangles: "
                        "box %.1f x %.1f x %.1f m from (%.1f %.1f %.1f), longest edge %.1f m, %u "
                        "triangles over %.0f m; %s\n",
                        (unsigned long long)copy.frame, copy.shader, copy.pixel_shader,
                        copy.vertices, copy.triangles, b[3] - b[0], b[4] - b[1], b[5] - b[2], b[0],
                        b[1], b[2], edge, long_triangles, HeldLongEdge,
                        HeldOrigin(copy.culled).c_str());
        }
    }
    measured.diagnostics.clear();
}

u32 RtGeometryCache::PrepareDraw(const DrawInfo& draw, Rt::Skip& outcome) {
    outcome = Rt::Skip::Capped;
    if (!active || !draw.constants || !draw.indices || !draw.vertices.count) {
        return 0;
    }
    ++ps_draws[draw.pixel_shader][0];
    ++frame_draw_number;
    const bool pane = Rt::IsForwardPane(draw.key.shader, draw.pixel_shader, draw.key.index_count);
    if (!pane) {
        model_drawn[ModelKey(draw.key.index_count, draw.vertices.count)] = frame;
    }
    // Known entries are still looked up without room for a capture: their last_seen says which
    // of two alternatives is drawn (CachePolicy::UpdateAlternatives).
    const bool room = params_used < StaticParamsPerFrame;
    // One entry per instance when the caller resolved each instance's placement (instanced
    // vegetation: the batch is a per-frame packed list), else one entry for the draw.
    const bool per_instance = !draw.instance_placements.empty();
    const u32 parts = per_instance ? u32(draw.instance_placements.size()) : 1;
    Rt::DrawKey mesh_key = draw.key;
    if (per_instance) {
        mesh_key.instances = 1;
        mesh_key.first_instance = 0;
    }
    if (policy.IsDynamic(mesh_key)) {
        return PrepareDynamic(draw, outcome);
    }
    // A blend-skinned mesh (its VS blends several bones per vertex: a character) whose palette
    // the GPU fills (zeros at record time, so its key never follows the pose) is animated from
    // its first draw; cached, it would be a frozen copy with a stale shadow. Skinned pieces
    // with a palette the CPU reads keep the usual rules: their key follows their bones and is
    // stable while they stand still. BB_RT_SKINNED_LIVE=0: off (the frozen-copy rules).
    static const bool skinned_live = [] {
        const char* env = std::getenv("BB_RT_SKINNED_LIVE");
        return !env || std::atoi(env) != 0;
    }();
    if (skinned_live && draw.skin_bones >= 2 && draw.gpu_root) {
        policy.MarkDynamic(mesh_key);
        if (skinned_logged < MaxSkinnedLogged) {
            ++skinned_logged;
            if (BbPtLog::Detailed()) {
                std::printf("RT cache: frame %llu: skinned, placed by the GPU: traced live: vs %08x "
                            "ps %08x, %u bones a vertex, %u tris, %u vertices\n",
                            (unsigned long long)frame, u32(draw.key.shader), u32(draw.pixel_shader),
                            draw.skin_bones, draw.key.index_count / 3, draw.vertices.count);
            }
        }
        return PrepareDynamic(draw, outcome);
    }
    // A part of one of the game's moving objects (a door, a gate: RtMovableObjects): cached,
    // with its positions kept, and refitted every frame it is drawn near the camera.
    const RtMovableObjects::Mesh* const movable = pane ? nullptr : MovableDraw(draw);
    struct Part {
        u32 instance;
        Rt::DrawKey key;
        u32 entry; ///< re-check, refit: the cached entry
        bool recheck;
        bool refit = false;
        bool depth_check = false; ///< a probe re-check: also the clip depth's offset
        bool window_recheck = false;
    };
    const float camera_position[3] = {draw.constants[183], draw.constants[187],
                                      draw.constants[191]};
    // Swaying foliage near the camera: the distance from the camera to the entry's box.
    const auto near_camera = [&](const Rt::Entry& entry) {
        float squared = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const float d = std::max({entry.min[i] - camera_position[i], 0.0f,
                                      camera_position[i] - entry.max[i]});
            squared += d * d;
        }
        return squared <= RefitRadius * RefitRadius;
    };
    const auto within = [&](const Rt::Entry& entry, float radius) {
        float squared = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const float d = std::max({entry.min[i] - camera_position[i], 0.0f,
                                      camera_position[i] - entry.max[i]});
            squared += d * d;
        }
        return squared <= radius * radius;
    };
    static thread_local std::vector<Part> wanted;
    wanted.clear();
    bool unstable = false;
    // Per-instance draws skip the crowd condemnation (a map batch shows new instances as
    // the view changes). A draw none of whose placements is ever known or stable is no batch,
    // though: it is an animated mesh whose matrices churn, and would otherwise never be
    // traced. A batch entering view is all-new for one frame and stabilises long before
    // NoteUnstable's forty; a character churns every frame.
    bool any_present = false;
    const auto due_first_window_check = [&](u32 index) {
        if (!draw.marks) {
            return false;
        }
        const auto& e = policy.Entries()[index];
        if (!e.bounded || !e.probation || e.checks != 0 || !e.next_check || frame < e.next_check ||
            e.evicted || e.dynamic || e.movable || e.hidden || e.gone || e.superseded) {
            return false;
        }
        const auto marks = draw.marks->CurrentEntryMarks(index);
        return marks && (*marks & RtMeshMarks::TintedWindow) != 0;
    };
    const auto can_issue_window_recheck = [&] {
        return window_rechecks_this_frame < WindowRechecksPerFrame &&
               rechecks_this_frame < RechecksPerFrame + WindowRechecksPerFrame &&
               !window_recheck_slots_full;
    };
    const auto queue_recheck = [&](u32 instance, const Rt::DrawKey& key, u32 index,
                                   bool depth_check) {
        if (rechecks_this_frame < RechecksPerFrame) {
            wanted.push_back({instance, key, index, true, false, depth_check});
            return true;
        }
        // Reserve up to four extra first checks so marked tinted windows can light sooner.
        if (can_issue_window_recheck() && due_first_window_check(index)) {
            wanted.push_back({instance, key, index, true, false, depth_check, true});
        }
        // Keep the ordinary swaying-foliage refit that runs when the budget is full.
        return false;
    };
    for (u32 i = 0; i < parts; ++i) {
        Rt::DrawKey key = mesh_key;
        if (per_instance) {
            key.placement = draw.instance_placements[i];
        }
        bool twin = false;
        if (const auto found = policy.Find(key, frame, &twin)) {
            any_present = true;
            auto& entry = policy.Entries()[*found]; // gpu_check below
            // The entry's mesh was condemned as animated under another key (an instanced
            // draw's crowd key, a twin's) that this draw's key does not share, so IsDynamic
            // above let it through: the entry is out of the TLAS and the draw is not traced
            // live, so the mesh would be in neither BLAS. Its key is marked animated too (the
            // top check takes its next draws) and this draw is traced live now.
            if (entry.dynamic) {
                policy.MarkDynamic(mesh_key);
                if (condemned_draw_logged < 16) {
                    ++condemned_draw_logged;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT cache: frame %llu: a draw of a condemned mesh by another "
                                    "key: vs %08x ps %08x, %u tris x %u, entry %u%s: this key marked "
                                    "animated too, traced live from now on\n",
                                    (unsigned long long)frame, u32(draw.key.shader),
                                    u32(draw.pixel_shader), draw.key.index_count / 3,
                                    draw.key.instances, *found, twin ? " (a twin's)" : "");
                    }
                }
                return PrepareDynamic(draw, outcome);
            }
            const bool probed = s32(*found) == probe_entry;
            bool inside_check = false;
            if (probed) {
                probe_cull = draw.cull;
                if (!probe_draw_number) {
                    probe_draw_number = frame_draw_number;
                    probe_depth_image = draw.depth_image;
                }
                if (frame % ProbeEvery == 0 && probe_draws + probe_twin_draws < ProbeDrawsLogged) {
                    LogProbeDraw(draw, *found, twin ? "the picked mesh, as a twin"
                                                    : "the picked mesh");
                }
                ++(twin ? probe_twin_draws : probe_draws);
            } else if (frame % ProbeEvery == 0 && probe_entry >= 0 &&
                       u32(probe_entry) < policy.Entries().size() &&
                       probe_inside_logged < ProbeInsideLogged && entry.bounded) {
                const auto& picked = policy.Entries()[probe_entry];
                if (picked.bounded && Rt::BoxInside(entry, picked) >= 0.9 &&
                    Rt::FootprintDensity(entry) > Rt::FootprintDensity(picked)) {
                    // The first few also get a depth re-check: what a plain piece measures.
                    inside_check = probe_inside_logged++ < ProbeInsideChecked;
                    LogProbeDraw(draw, *found, "denser, inside the picked mesh");
                }
            }
            // A twin's draw only counts as the entry's: re-captures and refits use the draws
            // the entry was captured from. An entry on probation is re-checked by them too: one
            // that only its twin's draws show would never be traced.
            if (!room) {
                continue;
            }
            if (twin) {
                if (entry.probation && entry.bounded && !entry.dynamic && entry.next_check &&
                    frame >= entry.next_check) {
                    queue_recheck(i, key, *found, false);
                }
                continue;
            }
            const bool probe_check = (probed && frame % ProbeEvery == 0) || inside_check;
            if (entry.movable) {
                // A moving object's part: its BLAS is refitted from this frame's capture, and
                // every MovableCheckEvery frames a re-capture brings its box up to date (no other
                // re-checks: a move is no reason to evict it).
                if (entry.bounded && !entry.dynamic && within(entry, MovableRadius)) {
                    if ((probe_check || frame >= entry.gpu_check) &&
                        rechecks_this_frame < RechecksPerFrame) {
                        entry.gpu_check = frame + MovableCheckEvery;
                        wanted.push_back({i, key, *found, true, false, probe_check});
                    }
                    if (entry.ready &&
                        refit_triangles + entry.indices / 3 <= RefitTrianglesPerFrame &&
                        !RefitQueued(*found)) {
                        refit_triangles += entry.indices / 3;
                        ++movable_refits;
                        wanted.push_back({i, key, *found, false, true});
                    }
                }
                continue;
            }
            // A GPU-placed entry near the camera (a door): a fast re-check of its own.
            bool gpu_check = false;
            // Character-like entries have their own fast re-checks (FastRecheckDelays).
            if (entry.gpu_root && !MaybeAnimated(entry) && entry.bounded && !entry.dynamic &&
                frame >= entry.gpu_check &&
                gpu_checks_this_frame < GpuChecksPerFrame &&
                rechecks_this_frame < RechecksPerFrame && within(entry, GpuCheckRadius)) {
                entry.gpu_check = frame + GpuCheckEvery;
                ++gpu_checks_this_frame;
                ++gpu_checks;
                gpu_check = true;
            }
            const bool recheck = entry.bounded && !entry.dynamic &&
                                 (probe_check || gpu_check ||
                                  (entry.next_check && frame >= entry.next_check)) &&
                                 queue_recheck(i, key, *found, probe_check);
            if (!recheck && entry.alpha && entry.ready && entry.bounded && !entry.dynamic &&
                refit_triangles + entry.indices / 3 <= RefitTrianglesPerFrame &&
                near_camera(entry) && !RefitQueued(*found)) {
                refit_triangles += entry.indices / 3;
                wanted.push_back({i, key, *found, false, true});
            }
            continue;
        }
        if (!room) {
            continue;
        }
        const bool stable = per_instance ? policy.SeenAgain(key, frame, StableWindow)
                                         : policy.Stable(key, frame, StableFrames);
        if (!stable) {
            // Packed batches (per-instance placements) show new instances as the view
            // changes: only the re-capture decides that such a mesh is animated. An instanced
            // draw without them is a skinned crowd (a new bone palette every frame): it counts
            // as one mesh whatever its instance count, and turns animated as characters do.
            // BB_RT_NO_CROWDS=1: instanced crowds stay out of the trace.
            static const bool no_crowds = [] {
                const char* env = std::getenv("BB_RT_NO_CROWDS");
                return env && std::atoi(env) != 0;
            }();
            bool condemned = false;
            if (draw.key.instances == 1) {
                condemned = policy.NoteUnstable(key, frame);
            } else if (!per_instance && !no_crowds) {
                Rt::DrawKey crowd = key;
                crowd.instances = 1;
                crowd.first_instance = 0;
                condemned = policy.NoteUnstable(crowd, frame);
            }
            if (condemned) {
                // Always logged: a static mesh condemned this way floods the dynamic budget.
                std::printf("RT cache: frame %llu: mesh condemned for instability: vs %08x ps "
                            "%08x, %u tris, %u vertices x %u, largest buffer %u\n",
                            (unsigned long long)frame, u32(draw.key.shader), u32(draw.pixel_shader),
                            draw.key.index_count / 3, draw.vertices.count, draw.key.instances,
                            draw.largest_buffer);
            }
            NoteSkipped(draw, condemned ? "condemned: animated from now on"
                                        : "unstable: not yet drawn 8 frames in a row");
            unstable = true;
            continue;
        }
        any_present = true;
        wanted.push_back({i, key, 0, false});
    }
    if (per_instance && draw.key.instances != 1 && unstable && !any_present) {
        if (policy.NoteUnstable(mesh_key, frame)) {
            std::printf("RT cache: frame %llu: mesh condemned for instability (per-instance, "
                        "no placement ever stable): vs %08x ps %08x, %u tris, %u vertices x "
                        "%u\n",
                        (unsigned long long)frame, u32(draw.key.shader), u32(draw.pixel_shader),
                        draw.key.index_count / 3, draw.vertices.count, draw.key.instances);
        }
    }
    if (wanted.empty()) {
        outcome = unstable ? Rt::Skip::Unstable : Rt::Skip::Known;
        return 0;
    }
    const u32 total_vertices = draw.vertices.count * draw.key.instances;
    if (clip_used + total_vertices > policy.Limits().new_vertices_per_frame) {
        return 0; // Capped
    }
    if (!UpdateCamera(draw.constants)) {
        return 0;
    }
    // Rebase before admission: the policy budgets the exact index count. Per-instance entries
    // index their own instance's vertices only.
    const u32 lowest = u32(s32(draw.vertices.first) - draw.key.base_vertex);
    const u32 entry_instances = per_instance ? 1 : draw.key.instances;
    static thread_local std::vector<u32> rebased;
    // Re-checks and refits keep their entry's indices.
    const bool any_new = std::any_of(wanted.begin(), wanted.end(),
                                     [](const Part& part) { return !part.recheck && !part.refit; });
    rebased.resize(any_new ? size_t(draw.key.index_count) * entry_instances : 0);
    const u32 count =
        !any_new ? 0
        : draw.index_size == 2
            ? Rt::RebaseIndices(std::span(static_cast<const u16*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, entry_instances, draw.restart,
                                rebased.data())
            : Rt::RebaseIndices(std::span(static_cast<const u32*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, entry_instances, draw.restart,
                                rebased.data());
    const u32 store_base = clip_used;
    // Alpha entries also capture two outputs per vertex (all of the draw's instances).
    const bool alpha_wanted = draw.alpha && draw.alpha_tested && attributes &&
                              attr_used + total_vertices <= AlphaCaptureVertices;
#ifndef BB_PT_PUBLIC
    const bool supported_alpha = draw.alpha && draw.alpha_tested;
    const u64 alpha_draw_vertices = u64(draw.vertices.count) * draw.key.instances;
    const bool temporary_alpha_cap =
        supported_alpha && attributes && alpha_draw_vertices <= AlphaCaptureVertices &&
        alpha_draw_vertices + attr_used > AlphaCaptureVertices;
#endif
    // So do opaque entries with a known albedo (their texture coordinates). Without room in the
    // capture this frame, new ones wait for a later frame rather than lose their texture.
    const bool surface_wanted =
        draw.surface && !draw.surface->program && !draw.alpha_tested && surface_table;
    // Or an albedo program: its inputs raw, DynamicPairs per vertex.
    const bool program_wanted =
        draw.surface && draw.surface->program && !draw.alpha_tested && surface_table;
    if ((surface_wanted || program_wanted) && any_new &&
        attr_used + total_vertices > AlphaCaptureVertices) {
        ++surface_deferred;
        return 0; // Capped
    }
    const u32 attr_base = attr_used;
    bool attrs_used = false;
    bool admitted = false, rechecking = false, refitting = false;
    for (const auto& part : wanted) {
        const u32 source = store_base + (per_instance ? part.instance * draw.vertices.count : 0);
        if (part.refit) {
            refit_captures.push_back({part.entry, source, last_matrix, last_use_w});
            refitting = true;
            continue;
        }
        if (part.recheck) {
            const bool first_window_check = due_first_window_check(part.entry);
            if (part.window_recheck && (!first_window_check || !can_issue_window_recheck())) {
                continue;
            }
            if (first_window_check) {
                const u32 serial = policy.Entries()[part.entry].serial;
                // Ordinary and priority checks share the same validation and its pending slot.
                if (std::ranges::any_of(captures, [&](const Capture& c) {
                        return c.entry == part.entry && c.recheck != NoRecheck;
                    }) ||
                    std::ranges::any_of(rechecks_pending, [&](const RecheckPending& p) {
                        return p.entry == part.entry && p.serial == serial;
                    })) {
                    continue;
                }
            }
            const u32 slot = AcquireRecheckSlot();
            if (slot == NoRecheck) {
                if (part.window_recheck) {
                    window_recheck_slots_full = true;
                }
                continue;
            }
            u32* box = recheck_mapped + size_t(slot) * BoundsWords;
            box[0] = box[1] = box[2] = box[3] = 0xffffffffu;
            box[4] = box[5] = box[6] = box[7] = 0;
            Capture capture{part.entry, source, last_matrix, last_use_w, slot};
            if (part.depth_check) {
                // The projection's z row (constants 200-215: clip = M (world - camera, 1)) over
                // world positions.
                const float* z = draw.constants + 208;
                capture.depth_check = true;
                capture.uv_transform = {z[0], z[1], z[2],
                                        z[3] - z[0] * camera_position[0] -
                                            z[1] * camera_position[1] -
                                            z[2] * camera_position[2]};
            }
            captures.push_back(capture);
            ++rechecks_this_frame;
            if (part.window_recheck) {
                ++window_rechecks_this_frame;
            }
            rechecking = true;
            continue;
        }
        // Alpha entries keep their world positions; opaque ones need room in the ring.
        const u64 part_vertices = u64(draw.vertices.count) * part.key.instances;
#ifndef BB_PT_PUBLIC
        auto alpha_retry = alpha_retry_pending.end();
        if (retry_alpha && supported_alpha && !movable && !pane && count >= 3) {
            alpha_retry = alpha_retry_pending.find(part.key);
            const bool retry_pressure = temporary_alpha_cap &&
                                        part_vertices <= alpha_space.Capacity() - alpha_space.Used();
            if (retry_pressure && alpha_retry == alpha_retry_pending.end()) {
                if (alpha_retry_pending.size() < AlphaRetryKeys) {
                    alpha_retry =
                        alpha_retry_pending.emplace(part.key, AlphaRetry{frame, frame}).first;
                    ++alpha_retry_started;
                } else {
                    ++alpha_retry_full;
                }
            }
            if (alpha_retry != alpha_retry_pending.end()) {
                alpha_retry->second.last = frame;
                // Wait for a fresh draw without holding capture memory or creating a partial row.
                if (retry_pressure && frame - alpha_retry->second.first < AlphaRetryFrames) {
                    continue;
                }
            }
        }
#endif
        const auto alpha_offset =
            alpha_wanted ? alpha_space.Allocate(part_vertices) : std::nullopt;
        const bool as_alpha = alpha_offset.has_value();
        // A moving object's opaque part keeps its positions there too: its refits update its
        // BLAS from them. Without room it is cached like a wall (the re-checks see it move).
        const RtMovableObjects::Mesh* const part_movable =
            movable && !not_movable.contains(part.key) ? movable : nullptr;
        const auto movable_offset =
            part_movable && !as_alpha ? alpha_space.Allocate(part_vertices) : std::nullopt;
        if (part_movable && !as_alpha && !movable_offset) {
            ++movable_unplaced;
        }
        if (!as_alpha && !movable_offset && !RingAllocate(part_vertices, false)) {
            ++ring_waits;
            continue; // ring full until earlier entries are built: next frames
        }
        u32 entry_index = 0;
        const auto verdict = policy.Consider(part.key, draw.vertices.count, count, frame, entry_index);
        if (verdict != Rt::CachePolicy::Result::Admitted) {
            using Result = Rt::CachePolicy::Result;
            NoteSkipped(draw, verdict == Result::FrameCap ? "frame cap: this frame's new captures"
                              : verdict == Result::Full  ? "cache full"
                              : verdict == Result::Known ? "known already"
                                                         : "invalid draw");
            if (alpha_offset) {
                alpha_space.Free(*alpha_offset, part_vertices); // untouched: reusable at once
            }
            if (movable_offset) {
                alpha_space.Free(*movable_offset, part_vertices);
            }
            continue;
        }
        auto& entry = policy.Entries()[entry_index];
#ifndef BB_PT_PUBLIC
        if (supported_alpha && !as_alpha) {
            if (movable_offset) {
                ++alpha_cap_movable;
            } else if (!attributes) {
                ++alpha_cap_resource;
            } else if (alpha_draw_vertices > AlphaCaptureVertices) {
                ++alpha_cap_oversize;
            } else if (temporary_alpha_cap) {
                ++alpha_cap_transient;
            } else {
                ++alpha_cap_arena;
            }
        }
        if (alpha_retry != alpha_retry_pending.end()) {
            if (as_alpha) {
                ++alpha_retry_recovered;
            } else if (temporary_alpha_cap && frame - alpha_retry->second.first >= AlphaRetryFrames) {
                ++alpha_retry_timed_out;
            } else {
                ++alpha_retry_other_fallback;
            }
            alpha_retry_pending.erase(alpha_retry);
        }
#endif
        entry.alpha_tested = draw.alpha_tested;
        // Back faces culled (and not front faces: then nothing would show), and the winding.
        entry.raster = ((draw.cull & 3u) == 1u ? Rt::RasterCullBack : 0) |
                       ((draw.cull & 4u) != 0u ? Rt::RasterFrontCw : 0);
        Capture capture{entry_index, source, last_matrix, last_use_w, NoRecheck};
        if (as_alpha) {
            entry.alpha = true;
            entry.alpha_vertex_offset = *alpha_offset;
            entry.vertex_offset = WorldRingVertices + *alpha_offset;
            entry.alpha_layer = draw.alpha->layer;
            ++alpha_entries;
            capture.attr_base = attr_base + (source - store_base);
            capture.alpha_select = draw.alpha->select;
            capture.uv_transform = draw.alpha->uv_transform;
            attrs_used = true;
            // Read by shadow rays once the entry's TLAS instance says alpha (after conversion).
            const u32 row[4] = {u32(entry.alpha_vertex_offset), u32(entry.index_offset),
                                entry.alpha_layer, std::bit_cast<u32>(draw.alpha->threshold)};
            std::memcpy(alpha_table_mapped + (1 + size_t(entry_index)) * 4, row, sizeof(row));
        } else if (movable_offset) {
            // Freed with the entry (EvictEntry); no alpha table row: rays see it opaque.
            entry.alpha_vertex_offset = *movable_offset;
            entry.vertex_offset = WorldRingVertices + *movable_offset;
        } else {
            entry.vertex_offset = *RingAllocate(entry.vertices, true, entry_index);
            if (draw.alpha && draw.alpha_tested) {
                ++alpha_full;
            }
        }
        if (surface_table_mapped) {
            // The entry's surface row: its texture coordinates and texture, else none.
            u32 rows[8] = {};
            if (const auto surface_offset =
                    surface_wanted ? surface_space.Allocate(entry.vertices) : std::nullopt) {
                capture.attr_base = attr_base + (source - store_base);
                capture.alpha_select = SurfaceFlag | draw.surface->select;
                capture.uv_transform = draw.surface->uv_transform;
                capture.surface_offset = *surface_offset;
                attrs_used = true;
                entry.surface_offset = *surface_offset;
                entry.surface_count = entry.vertices;
                rows[0] = u32(*surface_offset) + 1;
                rows[1] = u32(entry.index_offset);
                rows[2] = draw.surface->layer;
                for (int k = 0; k < 3; ++k) {
                    rows[4 + k] = std::bit_cast<u32>(draw.surface->tint[k]);
                }
                ++surface_entries;
            } else if (surface_wanted) {
                ++surface_full;
            } else if (program_wanted) {
                const u64 pairs = u64(DynamicPairs) * entry.vertices;
                const auto pair_offset = surface_space.Allocate(pairs);
                const auto program = pair_offset ? StaticProgram(*draw.surface) : std::nullopt;
                if (program) {
                    capture.attr_base = attr_base + (source - store_base);
                    capture.alpha_select = SurfaceFlag | SurfacePairs | SurfaceRaw;
                    capture.uv_transform = {1.0f, 0.0f, 1.0f, 0.0f};
                    capture.surface_offset = *pair_offset;
                    attrs_used = true;
                    entry.surface_offset = *pair_offset;
                    entry.surface_count = u32(pairs);
                    rows[0] = u32(*pair_offset) + 1;
                    rows[1] = u32(entry.index_offset);
                    rows[2] = SurfaceProgram;
                    rows[4] = u32(*program);
                    rows[5] = draw.surface->program_info;
                    rows[6] = draw.surface->program_layers;
#ifndef BB_PT_PUBLIC
                    if (!part_movable && !as_alpha) {
                        // StaticProgram keeps the original input slots. Match CPU words here
                        // to avoid reading back from the write-only upload mapping.
                        rows[3] = Rt::DirectMaterialId(rows[5], draw.surface->program_words) << 8;
                    }
#endif
                    ++surface_programs;
                } else {
                    if (pair_offset) {
                        surface_space.Free(*pair_offset, pairs); // untouched
                    }
                    ++surface_programs_full;
                }
            } else if (as_alpha && draw.surface && !draw.surface->program) {
                if (SameCoords(*draw.alpha, *draw.surface)) {
                    rows[0] = u32(entry.alpha_vertex_offset) + 1;
                    rows[1] = u32(entry.index_offset);
                    rows[2] = draw.surface->layer;
                    rows[3] = SurfaceAlphaCoords;
                    for (int k = 0; k < 3; ++k) {
                        rows[4 + k] = std::bit_cast<u32>(draw.surface->tint[k]);
                    }
                    ++alpha_coloured;
                } else {
                    ++alpha_coords_differ;
                }
            }
            std::memcpy(surface_table_mapped + (1 + 2 * size_t(entry_index)) * 4, rows,
                        sizeof(rows));
        }
        entry.largest_buffer = draw.largest_buffer;
        entry.gpu_root = draw.instance_placements.size() <= 1 ? draw.gpu_root : 0;
        entry.gpu_check = frame + GpuCheckEvery;
        entry.movable = part_movable && (as_alpha || movable_offset);
        // Traced once a re-capture matched; a moving object's part at once (its re-captures
        // only update its box).
        entry.probation = !entry.movable && MaybeAnimated(entry);
        if (entry.movable) {
            ++movable_admitted;
            if (movable_logged < MaxMovableLogged) {
                ++movable_logged;
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u: part of a moving object (%s mesh %u LOD %u, %u "
                                "placements%s): vs %08x ps %08x, %u tris, %u vertices%s: refitted "
                                "while drawn\n",
                                entry_index, part_movable->model.c_str(), part_movable->index,
                                part_movable->lod, part_movable->placements,
                                part_movable->event ? ", moved by events" : "",
                                u32(draw.key.shader), u32(draw.pixel_shader), count / 3,
                                draw.vertices.count, as_alpha ? ", alpha-tested" : "");
                }
            }
        }
        entry.pixel_shader = draw.pixel_shader;
        entry.capture_camera = {draw.constants[183], draw.constants[187], draw.constants[191]};
        std::memcpy(index_mapped + entry.index_offset, rebased.data(), size_t(count) * 4);
        u32* box = bounds_mapped + size_t(entry_index) * BoundsWords;
        box[0] = box[1] = box[2] = box[3] = 0xffffffffu; // empty: min starts high, max low
        box[4] = box[5] = box[6] = box[7] = 0;
        std::fill(box + ShapeWord, box + BoundsWords, 0u);
        captures.push_back(capture);
        admitted = true;
    }
    if (!admitted && !rechecking && !refitting) {
        return 0; // Capped
    }
    clip_used += total_vertices;
    outcome = admitted ? Rt::Skip::Admitted : Rt::Skip::Known;
    if (attrs_used) {
        attr_used += total_vertices;
        if (program_wanted) {
            return WriteParam(store_base, draw, attr_base, draw.surface->outputs,
                              draw.surface->extra_outputs);
        }
        return WriteParam(store_base, draw, attr_base,
                          surface_wanted ? draw.surface->outputs : draw.alpha->outputs);
    }
    return WriteParam(store_base, draw);
}

void RtGeometryCache::LogProbeDraw(const DrawInfo& draw, u32 entry, const char* what) {
    static constexpr const char* Funcs[8] = {"never", "less", "equal", "less-equal",
                                             "greater", "not-equal", "greater-equal", "always"};
    const auto& e = policy.Entries()[entry];
    const u32 d = draw.depth;
    std::printf("RT probe mesh: frame %llu draw #%u, entry %u (%s): vs %08x ps %08x, %u tris, "
                "box (%.2f %.2f %.2f)-(%.2f %.2f %.2f); cull back %u front %u, front face %s; "
                "depth test %s%s, write %u; stencil %s, ref %02x mask %02x write %02x; depth "
                "bias scale %g offset %g; viewport scale (%.0f %.0f) offset (%.0f %.0f), depth "
                "scale %g offset %g range %g-%g; camera %.2f %.2f %.2f\n",
                (unsigned long long)frame, frame_draw_number, entry, what, u32(e.key.shader),
                u32(draw.pixel_shader), e.indices / 3, e.min[0], e.min[1], e.min[2], e.max[0],
                e.max[1], e.max[2], draw.cull & 1u, (draw.cull >> 1) & 1u,
                (draw.cull & 4u) ? "cw" : "ccw", (d & 2u) ? Funcs[(d >> 4) & 7u] : "off",
                (d & 8u) ? " (bounds)" : "", (d >> 2) & 1u,
                (d & 1u) ? Funcs[(d >> 8) & 7u] : "off", draw.stencil & 0xffu,
                (draw.stencil >> 8) & 0xffu, (draw.stencil >> 16) & 0xffu, draw.poly_offset[0],
                draw.poly_offset[1], draw.viewport[0], draw.viewport[1], draw.viewport[2],
                draw.viewport[3], draw.viewport_depth[0], draw.viewport_depth[1],
                draw.viewport_depth[2], draw.viewport_depth[3], draw.constants[183],
                draw.constants[187], draw.constants[191]);
    // The camera matrix the capture converts with (constants 200-215, clip = M (world -
    // camera, 1)), to compare with the clip depth the probe's re-captures measure.
    const float* m = draw.constants + 200;
    std::printf("  matrix x (%.7g %.7g %.7g %.7g) y (%.7g %.7g %.7g %.7g) z (%.7g %.7g %.7g "
                "%.7g) w (%.7g %.7g %.7g %.7g)\n",
                m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12],
                m[13], m[14], m[15]);
}

void RtGeometryCache::NoteCapped(const DrawInfo& draw, const char* why) {
    ++dynamic_capped;
    if (frame / 600 != capped_window) {
        capped_window = frame / 600;
        capped_logged = 0;
    }
    if (capped_logged++ < 4) {
        std::printf("RT dynamic: draw left out, over the budget (%s): vs %08x ps %08x, %u "
                    "vertices x %u, %u indices%s; this frame so far %zu alpha parts, %u alpha "
                    "vertices, %u vertices\n",
                    why, u32(draw.key.shader), u32(draw.pixel_shader), draw.vertices.count,
                    draw.key.instances, draw.key.index_count,
                    draw.alpha_tested ? ", alpha-tested" : "", dynamic_alpha_parts.size(),
                    u32(dynamic_alpha_vertices), u32(dynamic_vertices));
    }
}

void RtGeometryCache::NoteSkipped(const DrawInfo& draw, const char* why) {
    if (frame_skips.size() < MaxFrameSkips) {
        frame_skips.push_back({draw.key.shader, draw.pixel_shader, draw.key.index_count / 3,
                               draw.vertices.count, std::max(draw.key.instances, 1u), why});
    }
}

void RtGeometryCache::RecordAlphaBoundsCopy(u32 slot, size_t parts, bool to_device) {
    const vk::DeviceSize first = vk::DeviceSize(slot) * AlphaBoundsRows * BoundsWords * sizeof(u32);
    const vk::BufferCopy rows{first, first, parts * BoundsWords * sizeof(u32)};
    const vk::Buffer host = alpha_bounds->buffer, device = alpha_bounds_gpu->buffer;
    scheduler.EndRendering();
    if (to_device) {
        // The rows go in before the conversion; its last reader was the copy out of this slot
        // FrameSlots frames ago and the conversion's atomics.
        scheduler.Record([host, device, rows](vk::CommandBuffer cmd) {
            const vk::MemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer |
                                vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask =
                    vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
            cmd.copyBuffer(host, device, rows);
            const vk::MemoryBarrier2 in{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &in});
        });
        return;
    }
    // Out after the conversion; ReadAlphaBounds waits for this frame's tick.
    scheduler.Record([host, device, rows](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 out{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &out});
        cmd.copyBuffer(device, host, rows);
        const vk::MemoryBarrier2 read{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &read});
    });
}

void RtGeometryCache::ReadAlphaBounds(u32 slot) {
    auto& keys = live_alpha_keys[slot];
    auto& measured_trees = tree_measures[slot];
    tree_samples.clear();
    if (!alpha_bounds || keys.empty()) {
        measured_trees.clear();
        keys.clear();
        return;
    }
    const u32* rows =
        static_cast<const u32*>(alpha_bounds->mapped) + size_t(slot) * AlphaBoundsRows * BoundsWords;
    for (size_t part = 0; part < keys.size() && part < DynamicAlphaDraws; ++part) {
        const auto record = live_alpha.find(keys[part]);
        if (record == live_alpha.end()) {
            continue; // forgotten since
        }
        const u32* box = rows + part * BoundsWords;
        std::array<float, 3> lo, hi;
        bool empty = false;
        for (int i = 0; i < 3; ++i) {
            lo[i] = FromOrdered(box[i]);
            hi[i] = FromOrdered(box[4 + i]);
            empty |= !(lo[i] <= hi[i]); // no index measured, or a non-finite position
        }
        if (empty) {
            continue;
        }
        record->second.min = lo;
        record->second.max = hi;
        record->second.boxed = true;
        if (!live_alpha_camera_valid) {
            continue;
        }
        // The camera to the nearest point of the box (0 inside it).
        float d2 = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const float c = std::clamp(live_alpha_camera[i], lo[i], hi[i]) - live_alpha_camera[i];
            d2 += c * c;
        }
        record->second.distance = std::sqrt(d2);
    }
    for (const auto& measure : measured_trees) {
        if (frame - measure.frame != FrameSlots || measure.row >= AlphaBoundsRows) {
            continue;
        }
        const u32* box = rows + size_t(measure.row) * BoundsWords;
        tree_samples.push_back({measure, {FromOrdered(box[0]), FromOrdered(box[1]),
                                           FromOrdered(box[2]), FromOrdered(box[4]),
                                           FromOrdered(box[5]), FromOrdered(box[6])}});
    }
    measured_trees.clear();
    keys.clear();
}

bool RtGeometryCache::HasLiveTreeSamples() const {
    return tree_match_frame == frame && !tree_samples.empty();
}

bool RtGeometryCache::LiveTreeReplaces(const Rt::Entry& e) const {
    if (!Rt::IsCachedTreeCandidate(e) || !HasLiveTreeSamples()) {
        return false;
    }
    return std::ranges::any_of(tree_samples, [&](const auto& sample) {
        const auto& measure = sample.measure;
        return Rt::TreeReplaces(e, measure.triangles, measure.vertices, sample.box, measure.frame);
    });
}

void RtGeometryCache::PlanLiveAlpha() {
    live_alpha_admitted.clear();
    live_alpha_planned = false;
    // Records unseen for long go (a despawned enemy, the last area's props).
    for (auto it = live_alpha.begin(); it != live_alpha.end();) {
        it = frame - it->second.last_seen > LiveAlphaForget ? live_alpha.erase(it) : std::next(it);
    }
    // Last frame's draws: a plan only when they did not all fit (it costs newcomers a reserve).
    struct Candidate {
        const Rt::DrawKey* key;
        const LiveAlphaRecord* record;
    };
    std::vector<Candidate> candidates;
    u64 vertices = 0, indices = 0;
    for (const auto& [key, record] : live_alpha) {
        if (record.last_seen + 1 == frame) {
            candidates.push_back({&key, &record});
            vertices += record.vertices;
            indices += record.indices;
        }
    }
    if (candidates.size() <= DynamicAlphaDraws && vertices <= DynamicAlphaVertices &&
        indices <= DynamicAlphaIndices) {
        return;
    }
    // Nearest first. A draw not measured yet (refused or new last frame) goes first: admitted
    // once, its box places it from then on. Ties keep a stable order (the key's hash).
    std::ranges::stable_sort(candidates, [](const Candidate& a, const Candidate& b) {
        const bool a_known = a.record->distance >= 0.0f, b_known = b.record->distance >= 0.0f;
        if (a_known != b_known) {
            return !a_known;
        }
        return a.record->distance < b.record->distance;
    });
    const u32 draws_budget = DynamicAlphaDraws - (DynamicAlphaDraws >> LiveAlphaReserveShift);
    const u32 vertices_budget =
        DynamicAlphaVertices - (DynamicAlphaVertices >> LiveAlphaReserveShift);
    const u32 indices_budget = DynamicAlphaIndices - (DynamicAlphaIndices >> LiveAlphaReserveShift);
    u32 draws = 0;
    vertices = indices = 0;
    for (const Candidate& c : candidates) {
        if (draws + 1 > draws_budget || vertices + c.record->vertices > vertices_budget ||
            indices + c.record->indices > indices_budget) {
            continue; // the next, smaller draw may still fit
        }
        live_alpha_admitted.insert(*c.key);
        ++draws;
        vertices += c.record->vertices;
        indices += c.record->indices;
    }
    live_alpha_planned = true;
}

bool RtGeometryCache::AdmitLiveAlpha(const DrawInfo& draw, u32 total_vertices, u32 index_room) {
    auto& record = live_alpha[draw.key];
    const bool planned = live_alpha_planned && record.last_seen + 1 == frame;
    record.last_seen = frame;
    record.pixel_shader = draw.pixel_shader;
    record.vertices = total_vertices;
    record.indices = index_room;
    record.instances = std::max(draw.key.instances, 1u);
    if (last_valid) {
        live_alpha_camera = {last_camera[3], last_camera[7], last_camera[11]};
        live_alpha_camera_valid = true;
    }
    if (planned && !live_alpha_admitted.contains(draw.key)) {
        ++live_alpha_plan_refused;
        return false;
    }
    return true;
}

// An alpha-tested part of an animated mesh (hair, cape): one geometry of this frame's dynamic
// alpha BLAS, with its alpha table row (1 + entries + slot * DynamicAlphaDraws + part).
u32 RtGeometryCache::PrepareDynamicAlpha(const DrawInfo& draw, Rt::Skip& outcome) {
    const u32 instances = draw.key.instances;
    const u32 total_vertices = draw.vertices.count * instances;
    const u64 index_room = u64(draw.key.index_count) * instances;
    const char* over = params_used >= ParamsPerFrame             ? "capture slots"
                       : dynamic_alpha_parts.size() >= DynamicAlphaDraws ? "alpha draws"
                       : clip_used + total_vertices > policy.Limits().new_vertices_per_frame
                           ? "capture vertices"
                       : attr_used + total_vertices > AlphaCaptureVertices ? "alpha capture"
                       : dynamic_alpha_vertices + total_vertices > DynamicAlphaVertices
                           ? "alpha vertices"
                       : dynamic_alpha_indices + index_room > DynamicAlphaIndices ? "alpha indices"
                       : index_room / 3 > DynamicAlphaTriangles ? "triangles a part"
                                                                 : nullptr;
    if (over) {
        params_refused += params_used >= ParamsPerFrame ? 1 : 0;
        NoteCapped(draw, over);
        return 0;
    }
    if (!UpdateCamera(draw.constants)) {
        return 0;
    }
    if (!AdmitLiveAlpha(draw, total_vertices, u32(index_room))) {
        NoteCapped(draw, "farther than the draws admitted, nearest first");
        return 0;
    }
    const u32 slot = u32(frame % FrameSlots);
    const u64 index_base = policy.Limits().indices + u64(slot) * DynamicAlphaIndices;
    const u32 lowest = u32(s32(draw.vertices.first) - draw.key.base_vertex);
    // Upload memory: written in order, never read back. Indices are local to the draw.
    u32* out = index_mapped + index_base + dynamic_alpha_indices;
    const u32 count =
        draw.index_size == 2
            ? Rt::RebaseIndices(std::span(static_cast<const u16*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, instances, draw.restart, out)
            : Rt::RebaseIndices(std::span(static_cast<const u32*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, instances, draw.restart, out);
    if (count < 3) {
        return 0;
    }
    const u32 part = u32(dynamic_alpha_parts.size());
    const u32 row[4] = {AlphaVertices + dynamic_alpha_vertices,
                        u32(index_base + dynamic_alpha_indices), draw.alpha->layer,
                        std::bit_cast<u32>(draw.alpha->threshold)};
    std::memcpy(alpha_table_mapped +
                    (1 + size_t(policy.Limits().entries) + slot * DynamicAlphaDraws + part) * 4,
                row, sizeof(row));
    // Its colour (SurfaceTable: after the animated draws' rows), on the alpha vertices.
    std::optional<DynamicCapture> raw;
    if (surface_table_mapped) {
        u32 rows[8] = {};
        // A program's inputs: the outputs the alpha capture holds (coordinates, factor).
        std::array<u32, 4> slots{};
        bool inputs = draw.surface && draw.surface->program;
        for (int s = 0; s < 4 && inputs; ++s) {
            const u32 output =
                ((s < 2 ? draw.surface->outputs : draw.surface->extra_outputs) >> (8 * (s & 1))) &
                0xffu;
            if (output == 0xffu) {
                continue; // no input
            }
            if (output == (draw.alpha->outputs & 0xffu)) {
                slots[s] = 0;
            } else if (output == ((draw.alpha->outputs >> 8) & 0xffu)) {
                slots[s] = 1;
            } else {
                inputs = false;
                ++dynamic_program_inputs;
            }
        }
        if (inputs) {
            const u32 first = SurfaceVertices + DynamicPairs * (DynamicVertices + dynamic_alpha_vertices);
            const size_t program_row =
                ProgramRow(slot, DynamicSurfaceDraws + u32(dynamic_alpha_parts.size()));
            WriteProgram(program_row, *draw.surface, slots);
            rows[0] = first + 1;
            rows[1] = row[1];
            rows[2] = SurfaceProgram;
            rows[4] = u32(program_row);
            rows[5] = draw.surface->program_info;
            rows[6] = draw.surface->program_layers;
            raw = DynamicCapture{clip_used, DynamicVertices + dynamic_alpha_vertices,
                                 total_vertices, last_matrix, last_use_w, attr_used,
                                 SurfaceFlag | SurfacePairs | SurfaceRaw,
                                 {1.0f, 0.0f, 1.0f, 0.0f}, first};
            ++dynamic_alpha_coloured;
            ++dynamic_alpha_programs;
        } else if (draw.surface && !draw.surface->program &&
                   SameCoords(*draw.alpha, *draw.surface)) {
            rows[0] = row[0] + 1;
            rows[1] = row[1];
            rows[2] = draw.surface->layer;
            rows[3] = SurfaceAlphaCoords;
            for (int k = 0; k < 3; ++k) {
                rows[4 + k] = std::bit_cast<u32>(draw.surface->tint[k]);
            }
            ++dynamic_alpha_coloured;
        }
        // Map pieces and moving trees let light through their leaves by default.
        // A foliage mark overrides the shader-based defaults.
        const int verdict = leaf_verdict ? leaf_verdict(draw.key.shader, draw.pixel_shader,
                                                        draw.key.index_count / 3,
                                                        draw.vertices.count)
                                         : 0;
        if (Rt::DynamicAlphaLeaf(verdict, MapPieceShader(draw.key.shader), draw.key.shader,
                                 draw.pixel_shader)) {
            rows[3] |= SurfaceLeaf;
            ++dynamic_alpha_leaves;
        }
        const size_t surface_row =
            1 + 2 * (size_t(policy.Limits().entries) + size_t(FrameSlots) * DynamicSurfaceDraws +
                     slot * DynamicAlphaDraws + part);
        std::memcpy(surface_table_mapped + surface_row * 4, rows, sizeof(rows));
    }
    const u32 store_base = clip_used;
    const u32 attr_base = attr_used;
    dynamic_captures.push_back({store_base, DynamicVertices + dynamic_alpha_vertices,
                                total_vertices, last_matrix, last_use_w, attr_base,
                                draw.alpha->select, draw.alpha->uv_transform,
                                AlphaVertices + dynamic_alpha_vertices, ~0u, false, part});
    if (raw) {
        dynamic_captures.push_back(*raw);
    }
    dynamic_alpha_parts.push_back({dynamic_alpha_vertices, total_vertices, dynamic_alpha_indices,
                                   count});
    if (alpha_bounds && instances && Rt::IsLiveTreeBatch(draw.key.shader, draw.pixel_shader)) {
        Rt::DrawKey batch = draw.key;
        batch.placement = 0;
        dynamic_alpha_parts.back().tree_batch = batch;
    }
    live_alpha_keys[slot].push_back(draw.key);
    clip_used += total_vertices;
    attr_used += total_vertices;
    dynamic_alpha_vertices += total_vertices;
    dynamic_alpha_indices += count;
    ++dynamic_alpha_draws;
    outcome = Rt::Skip::Dynamic;
    return WriteParam(store_base, draw, attr_base, draw.alpha->outputs);
}

// Albedo programs: after every frame slot's animated draw and alpha part rows, ProgramRows for
// each of them, slot by slot (`draw`: an animated draw, or DynamicSurfaceDraws + alpha part).
size_t RtGeometryCache::ProgramRow(u32 slot, u32 draw) const {
    const size_t draws = DynamicSurfaceDraws + DynamicAlphaDraws;
    return 1 + 2 * size_t(policy.Limits().entries) + 2 * size_t(FrameSlots) * draws +
           (size_t(slot) * draws + draw) * ProgramRows;
}

// A static entry's program: the rows of an identical program written earlier, else new ones.
std::optional<size_t> RtGeometryCache::StaticProgram(const DrawInfo::Surface& surface) {
    const u32 count = surface.program_info & 0xffu;
    // FNV-1a over the ops (constants included), outputs and layers.
    u64 hash = 0xcbf29ce484222325ull;
    const auto mix = [&](u32 word) {
        for (int i = 0; i < 4; ++i) {
            hash = (hash ^ ((word >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
        }
    };
    for (u32 i = 0; i < 2 * count; ++i) {
        mix(surface.program_words[i]);
    }
    mix(surface.program_info);
    mix(surface.program_layers);
    const size_t first = ProgramRow(0, 0) + size_t(FrameSlots) *
                                                (DynamicSurfaceDraws + DynamicAlphaDraws) *
                                                ProgramRows;
    if (const auto it = static_programs.find(hash); it != static_programs.end()) {
        return first + size_t(it->second) * ProgramRows;
    }
    if (static_programs.size() >= StaticPrograms) {
        return std::nullopt;
    }
    const u32 index = u32(static_programs.size());
    static_programs.emplace(hash, index);
    const size_t row = first + size_t(index) * ProgramRows;
    WriteProgram(row, surface, {0, 1, 2, 3});
    return row;
}

// A program's ops at `row`, two a row; its Attr ops' input slots renumbered by `slots` (the
// captured output each input is in).
void RtGeometryCache::WriteProgram(size_t row, const DrawInfo::Surface& surface,
                                   std::array<u32, 4> slots) {
    u32* out = surface_table_mapped + row * 4;
    const u32 count = surface.program_info & 0xffu;
    for (u32 i = 0; i < count; ++i) {
        u32 word = surface.program_words[2 * i];
        if ((word & 0xffu) == ProgramAttr) {
            const u32 a = (word >> 8) & 0xffu;
            word = (word & ~0xff00u) | ((slots[(a >> 2) & 3] * 4 + (a & 3)) << 8);
        }
        out[2 * i] = word;
        out[2 * i + 1] = surface.program_words[2 * i + 1];
    }
}

// Clip -> world from this draw's camera (one per frame in practice), into last_matrix.
bool RtGeometryCache::UpdateCamera(const float* constants) {
    const auto* camera = constants + 180;
    if (last_valid && std::memcmp(camera, last_camera.data(), sizeof(last_camera)) == 0) {
        camera_frame = frame;
        return true;
    }
    Rt::ClipToWorldTransform transform;
    if (!Rt::ClipToWorld(std::span<const float, 216>(constants, 216), transform)) {
        last_valid = false;
        return false;
    }
    std::memcpy(last_camera.data(), camera, sizeof(last_camera));
    camera_frame = frame;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            last_matrix[row * 4 + col] = float(transform.m[row * 4 + col]);
        }
    }
    last_use_w = transform.use_w;
    last_valid = true;
    return true;
}

// The RtCapture vertex shader's parameters: store this draw's clip positions at `store_base`.
u32 RtGeometryCache::WriteParam(u32 store_base, const DrawInfo& draw, u32 attr_base,
                                 u32 outputs, u32 extra_outputs) {
    const u32 slot = u32(frame % FrameSlots);
    const u32 param_index = 1 + slot * ParamsPerFrame + params_used++;
    u32* param = params_mapped + param_index * 8;
    param[0] = store_base;
    param[1] = draw.vertices.count;
    param[2] = draw.key.instances;
    param[3] = outputs ? extra_outputs : 0;
    param[4] = draw.vertices.first;
    param[5] = draw.key.first_instance;
    param[6] = attr_base;
    param[7] = outputs ? Shader::RtCapture::AttributeEnable | outputs : 0;
    params_ticks[slot] = scheduler.CurrentTick();
    return param_index;
}

// An animated mesh (CachePolicy::IsDynamic): captured every frame into the shared dynamic
// geometry, all instances, indices rebased onto its place there.
u32 RtGeometryCache::PrepareDynamic(const DrawInfo& draw, Rt::Skip& outcome) {
    outcome = Rt::Skip::Dynamic;
    // Forward draws arrive after the dynamic build. An unstable pane must never
    // fall back to the opaque character geometry and cast an unmarked shadow.
    if (Rt::IsForwardPane(draw.key.shader, draw.pixel_shader, draw.key.index_count)) {
        return 0;
    }
    ++ps_draws[draw.pixel_shader][1];
    if (std::find(dynamic_pixel_shaders.begin(), dynamic_pixel_shaders.end(),
                  draw.pixel_shader) == dynamic_pixel_shaders.end() &&
        dynamic_pixel_shaders.size() < 64) {
        dynamic_pixel_shaders.push_back(draw.pixel_shader);
    }
    if (!dynamic_world) {
        return 0;
    }
    // Drawn this frame, whatever the budgets say: RecordDynamic's removed-piece rule.
    if (draw.character_root &&
        std::ranges::find(frame_roots, draw.character_root) == frame_roots.end()) {
        frame_roots.push_back(draw.character_root);
    }
    if (draw.alpha_tested) {
        if (!draw.alpha || !alpha_table) {
            ++dynamic_alpha; // alpha test not reproduced, or off
            return 0;
        }
        return PrepareDynamicAlpha(draw, outcome);
    }
    if (held_world) {
        Rt::DrawKey mesh = draw.key;
        mesh.placement = 0;
        mesh.instances = 0;
        mesh.first_instance = 0;
        if (const auto it = held.find(mesh); it != held.end()) {
            if (it->second.last_seen != frame && it->second.last_drawn != frame) {
                it->second.overlapping_poses.clear();
                it->second.poses_checked = 0;
                it->second.last_overlap_check = 0;
                it->second.overlap_retried = false;
            }
            it->second.last_seen = frame;
            it->second.root = draw.character_root;
            std::memcpy(it->second.camera.data(), draw.constants + 180,
                        sizeof(it->second.camera));
        }
    }
    // No capture slot left: left out, its held copy too (a held slot refreshed from clip
    // positions nobody wrote this frame would hold stretched triangles).
    if (params_used >= ParamsPerFrame) {
        ++params_refused;
        NoteCapped(draw, "capture slots");
        return 0;
    }
    const u32 instances = draw.key.instances;
    const u32 total_vertices = draw.vertices.count * instances;
    const u64 index_room = u64(draw.key.index_count) * instances;
    const bool clip_full = clip_used + total_vertices > policy.Limits().new_vertices_per_frame;
    const char* over = clip_full ? "capture vertices"
                       : dynamic_vertices + total_vertices > DynamicVertices ? "vertices"
                       : dynamic_indices + index_room > DynamicIndices       ? "indices"
                                                                             : nullptr;
    // Over a dynamic budget (the clip buffer still has room): the draw's held copy is still
    // converted at this frame's pose and traced from the held BLAS, so the mesh does not drop
    // out of both BLAS.
    const bool held_only = over && !clip_full && held_world;
    if (over) {
        NoteCapped(draw, over);
        if (!held_only) {
            return 0;
        }
    }
    if (!UpdateCamera(draw.constants)) {
        return 0;
    }
    const u32 lowest = u32(s32(draw.vertices.first) - draw.key.base_vertex);
    static thread_local std::vector<u32> rebased;
    rebased.resize(index_room);
    const u32 count =
        draw.index_size == 2
            ? Rt::RebaseIndices(std::span(static_cast<const u16*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, instances, draw.restart,
                                rebased.data())
            : Rt::RebaseIndices(std::span(static_cast<const u32*>(draw.indices),
                                          draw.key.index_count),
                                lowest, draw.vertices.count, instances, draw.restart,
                                rebased.data());
    if (count < 3) {
        return 0;
    }
    if (!held_only) {
        // Upload memory: written in order, never read back.
        u32* out =
            dynamic_index_mapped + size_t(frame % FrameSlots) * DynamicIndices + dynamic_indices;
        // The values hashed as they are written (FNV-1a over the words): the index list is
        // put together anew every frame, and RtAccel may only update the BLAS in place while
        // every value is last frame's (RtDynamicGeometry::update).
        u64 hash = dynamic_topology ^ (u64(count) << 32 | dynamic_vertices);
        for (u32 i = 0; i < count; ++i) {
            const u32 value = rebased[i] + dynamic_vertices;
            out[i] = value;
            hash = (hash ^ value) * 0x100000001b3ull;
        }
        dynamic_topology = hash;
#ifndef BB_PT_PUBLIC
        if (LayoutStatsEnabled()) {
            // Local CPU indices omit this draw's aggregate vertex offset, which depends on order.
            u64 local = 0xcbf29ce484222325ull;
            for (u32 i = 0; i < count; ++i) {
                local = (local ^ rebased[i]) * 0x100000001b3ull;
            }
            Rt::DrawKey key = draw.key;
            key.placement = 0; // the animation palette changes with the pose
            layout_stats.draws.push_back(
                {local, (u64(total_vertices) << 32) | count, instances, Rt::DrawKeyHash{}(key)});
        }
#endif
    }
    const u32 store_base = clip_used;
    DynamicCapture capture{store_base, dynamic_vertices, total_vertices, last_matrix, last_use_w};
    capture.held_only = held_only;
    // Textures at ray hits: the draw's texture coordinates (DynamicPairs per vertex), its row
    // (RtDynamicGeometry::surface_row; triangles in the order of the dynamic index buffer).
    const bool textured = !held_only && draw.surface && surface_table_mapped &&
                          dynamic_surfaces < DynamicSurfaceDraws &&
                          attr_used + total_vertices <= AlphaCaptureVertices;
    if (textured && draw.surface->program) {
        // An albedo program: both inputs raw, its ops in the slot's program rows.
        capture.attr_base = attr_used;
        capture.alpha_select = SurfaceFlag | SurfacePairs | SurfaceRaw;
        capture.uv_transform = draw.surface->uv_transform;
        capture.alpha_target = SurfaceVertices + DynamicPairs * dynamic_vertices;
        const size_t program_row = ProgramRow(u32(frame % FrameSlots), dynamic_surfaces);
        WriteProgram(program_row, *draw.surface, {0, 1, 2, 3});
        const u32 rows[8] = {dynamic_indices / 3, count / 3, SurfaceProgram, 0,
                             u32(program_row), draw.surface->program_info,
                             draw.surface->program_layers, 0};
        const size_t row = 1 + 2 * (size_t(policy.Limits().entries) +
                                    size_t(frame % FrameSlots) * DynamicSurfaceDraws +
                                    dynamic_surfaces);
        std::memcpy(surface_table_mapped + row * 4, rows, sizeof(rows));
        ++dynamic_surfaces;
        ++dynamic_textured;
        ++dynamic_programs;
    } else if (textured) {
        const bool layered = draw.surface->overlay_layer != ~0u;
        capture.attr_base = attr_used;
        capture.alpha_select = SurfaceFlag | SurfacePairs | draw.surface->select |
                               (layered ? draw.surface->overlay_select << 8 : 0u);
        capture.uv_transform = draw.surface->uv_transform;
        capture.alpha_target = SurfaceVertices + DynamicPairs * dynamic_vertices;
        // (first triangle, triangles, layer, the layer's texture + 1), (tint rgb, its weight).
        u32 rows[8] = {dynamic_indices / 3, count / 3, draw.surface->layer,
                       layered ? draw.surface->overlay_layer + 1 : 0u};
        for (int k = 0; k < 3; ++k) {
            rows[4 + k] = std::bit_cast<u32>(draw.surface->tint[k]);
        }
        rows[7] = std::bit_cast<u32>(layered ? draw.surface->overlay : 0.0f);
        dynamic_overlay_left += !layered && draw.surface->overlay != 0.0f ? 1 : 0;
        auto seen = std::find_if(dynamic_seen.begin(), dynamic_seen.end(), [&](const auto& s) {
            return s.ps == draw.pixel_shader && s.layer == draw.surface->layer;
        });
        if (seen != dynamic_seen.end()) {
            ++seen->draws;
        } else if (dynamic_seen.size() < 24) {
            dynamic_seen.push_back({draw.pixel_shader, draw.surface->layer,
                                    draw.surface->overlay_layer, draw.surface->tint,
                                    draw.surface->overlay, 1});
        }
        const size_t row = 1 + 2 * (size_t(policy.Limits().entries) +
                                    size_t(frame % FrameSlots) * DynamicSurfaceDraws +
                                    dynamic_surfaces);
        std::memcpy(surface_table_mapped + row * 4, rows, sizeof(rows));
        ++dynamic_surfaces;
        ++dynamic_textured;
        dynamic_overlay += draw.surface->overlay != 0.0f ? 1 : 0;
    } else {
        auto it = std::find_if(dynamic_untextured.begin(), dynamic_untextured.end(),
                               [&](const auto& p) { return p.first == draw.pixel_shader; });
        if (it != dynamic_untextured.end()) {
            ++it->second;
        } else if (dynamic_untextured.size() < 32) {
            dynamic_untextured.push_back({draw.pixel_shader, 1});
        }
    }
    // Held dynamics: the same conversion also goes over the mesh's held slot, appended to the
    // frame when the game culls the mesh (RecordDynamic). Keyed without placement (a character's
    // bone palette changes it every frame) and without instance counts: instanced effects
    // resize every frame, and each size would allocate a fresh slot and evict the culled copies.
    if (held_world) {
        Rt::DrawKey mesh = draw.key;
        mesh.placement = 0;
        mesh.instances = 0;
        mesh.first_instance = 0;
        auto it = held.find(mesh);
        if (it != held.end() && it->second.vertex_count != total_vertices &&
            it->second.last_drawn != frame) {
            // Another vertex count (a LOD, an instanced effect resized): the slot no longer
            // fits, take a fresh one. Never twice a frame: the first draw's conversion already
            // targets the slot.
            held_space.Free(it->second.vertex_base, it->second.vertex_count);
            held_index_total -= u32(it->second.indices.size());
            held.erase(it);
            it = held.end();
        }
        if (it == held.end() && held_index_total + count <= HeldIndices) {
            auto offset = held_space.Allocate(total_vertices);
            while (!offset) {
                // The arena is full: the copy not drawn the longest gives way (the most stale) -
                // but never one culled within HeldKeepFrames, the shadow casters the arena is
                // for. Without room the draw goes unheld and tries again next frame.
                auto oldest = held.end();
                for (auto h = held.begin(); h != held.end(); ++h) {
                    if (frame - h->second.last_drawn > HeldKeepFrames &&
                        (oldest == held.end() ||
                         h->second.last_drawn < oldest->second.last_drawn)) {
                        oldest = h;
                    }
                }
                if (oldest == held.end()) {
                    break;
                }
                ++held_evicted;
                if (held_evict_logged < 8) {
                    ++held_evict_logged;
                    std::printf("RT held: frame %llu: copy evicted under pressure: vs %08x ps "
                                "%08x, %u vertices, not drawn for %llu frames (for vs %08x, %u "
                                "vertices)\n",
                                (unsigned long long)frame, oldest->second.shader,
                                oldest->second.pixel_shader, oldest->second.vertex_count,
                                (unsigned long long)(frame - oldest->second.last_drawn),
                                u32(draw.key.shader), total_vertices);
                }
                held_space.Free(oldest->second.vertex_base, oldest->second.vertex_count);
                held_index_total -= u32(oldest->second.indices.size());
                held.erase(oldest);
                offset = held_space.Allocate(total_vertices);
            }
            if (offset) {
                it = held.emplace(mesh, HeldMesh{.vertex_base = u32(*offset),
                                                 .vertex_count = total_vertices,
                                                 .indices = {},
                                                 .shader = u32(draw.key.shader),
                                                 .pixel_shader = u32(draw.pixel_shader),
                                                 .overlapping_poses = {}})
                         .first;
            } else {
                ++held_unheld;
            }
        }
        if (it != held.end() && it->second.last_drawn != frame) {
            auto& h = it->second;
            held_index_total += count;
            held_index_total -= u32(h.indices.size());
            h.indices.resize(count);
            for (u32 i = 0; i < count; ++i) {
                h.indices[i] = rebased[i] + h.vertex_base;
            }
            h.last_drawn = frame;
            h.pose_instances = draw.skin_bones >= 2 ? instances : 0;
            h.poses_checked = 0;
            h.last_overlap_check = 0;
            h.overlap_retried = false;
            h.overlapping_poses.clear();
            capture.held_target = h.vertex_base;
        }
        if (it != held.end() && !held_only) {
            it->second.last_dynamic = frame;
        }
    }
    if (held_only) {
        if (capture.held_target == ~0u) {
            return 0; // no slot: nothing to convert
        }
        ++held_overflow;
        dynamic_captures.push_back(capture);
        clip_used += total_vertices;
        return WriteParam(store_base, draw);
    }
    dynamic_captures.push_back(capture);
    clip_used += total_vertices;
    dynamic_vertices += total_vertices;
    if (held_bounds && draw.skin_bones >= 2) {
        // Placement follows the animated palette. Only stable draw identity and batch size
        // can tell whether the live geometry is new since the preceding frame.
        Rt::DrawKey live_key = draw.key;
        live_key.placement = 0;
        live_pose_draws.insert(live_key);
        if (!previous_live_pose_draws.contains(live_key)) {
            last_live_pose_arrival = frame;
        }
        const u32 per_instance = count / instances;
        for (u32 pose = 0; pose < instances && live_pose_spans.size() < HeldBoundsRows; ++pose) {
            live_pose_spans.push_back({dynamic_indices + pose * per_instance, per_instance});
        }
    }
    dynamic_indices += count;
    ++dynamic_draws;
    dynamic_triangles += count / 3;
    if (textured) {
        attr_used += total_vertices;
        return WriteParam(store_base, draw, capture.attr_base, draw.surface->outputs,
                          draw.surface->extra_outputs);
    }
    return WriteParam(store_base, draw);
}

// The world ring in vertices: entries are built in order, so space frees from the oldest.
// `commit` false only tests that `count` fits.
std::optional<u64> RtGeometryCache::RingAllocate(u64 count, bool commit, u32 entry) {
    if (count > WorldRingVertices) {
        return std::nullopt;
    }
    const u64 head = ring.empty() ? 0 : ring_head;
    const u64 tail = ring.empty() ? 0 : ring.front().offset;
    u64 offset;
    if (ring.empty() || head > tail) {
        if (head + count <= WorldRingVertices) {
            offset = head;
        } else if (count < tail) {
            offset = 0;
        } else {
            return std::nullopt;
        }
    } else if (head < tail && head + count < tail) {
        offset = head;
    } else {
        return std::nullopt;
    }
    if (commit) {
        ring.push_back({entry, policy.Entries()[entry].serial, offset, count});
        ring_head = offset + count;
    }
    return offset;
}

void RtGeometryCache::ReleaseWorld() {
    while (!ring.empty() && ring.front().release_tick &&
           scheduler.IsFree(ring.front().release_tick)) {
        ring.pop_front();
    }
}

void RtGeometryCache::NoteBuildRecorded(u32 entry, u32 serial, u64 tick) {
    for (auto& item : ring) {
        if (item.entry == entry && item.serial == serial) {
            item.release_tick = std::max(item.release_tick, tick);
            return;
        }
    }
}

void RtGeometryCache::NoteNeverBuilt(u32 entry, u32 serial) {
    NoteBuildRecorded(entry, serial, scheduler.CurrentTick());
}

u32 RtGeometryCache::AcquireRecheckSlot() {
    for (u32 i = 0; i < RecheckSlots; ++i) {
        const u32 slot = (recheck_next + i) % RecheckSlots;
        if (!recheck_busy[slot]) {
            recheck_busy[slot] = true;
            recheck_next = slot + 1;
            return slot;
        }
    }
    return NoRecheck;
}

// LOD swaps and reloads (CachePolicy alternatives): of two entries the game never draws together,
// only the one drawn last is traced. Each change is logged (the first MaxLogged).
void RtGeometryCache::UpdateAlternatives() {
    const auto changed = policy.UpdateAlternatives();
    constexpr u64 MaxLogged = 400;
    const auto entries = policy.Entries();
    for (const u32 i : changed) {
        const auto& e = entries[i];
        e.hidden ? ++alternatives_hidden : ++alternatives_shown;
        if (alternatives_logged++ < MaxLogged) {
            if (BbPtLog::Detailed()) {
                std::printf("RT cache: frame %llu entry %u %s (alternative): vs %08x geo %08x idx %llx "
                            "%u tris, created %llu, last drawn %llu, box (%.1f %.1f %.1f)-(%.1f %.1f "
                            "%.1f)\n",
                            (unsigned long long)frame, i, e.hidden ? "hidden" : "shown again",
                            u32(e.key.shader), u32(e.key.geometry), (unsigned long long)e.key.indices,
                            e.indices / 3, (unsigned long long)e.created_frame,
                            (unsigned long long)e.last_seen, e.min[0], e.min[1], e.min[2], e.max[0],
                            e.max[1], e.max[2]);
            }
        }
    }
}

// Broken props (CachePolicy::UpdateGone): entries drawn with a character pixel shader, fully on
// screen within GoneDistance and no longer drawn, stop being traced until drawn again. A
// character pixel shader draws mostly animated meshes (two thirds of its draws or more): a map
// shader with a few pieces wrongly marked animated must not count, or occluded map pieces in
// view would go "gone".
void RtGeometryCache::UpdateGone() {
    if (!last_valid) {
        return;
    }
    const std::array<float, 3> camera{last_camera[3], last_camera[7], last_camera[11]};
    std::array<float, 16> rows;
    std::memcpy(rows.data(), last_camera.data() + 20, sizeof(rows));
    const auto changed = policy.UpdateGone(frame, [&](const Rt::Entry& e) {
        const auto draws = ps_draws.find(e.pixel_shader);
        // Its model drawn within GoneAge frames by any key (the live-traced batch the game
        // switched to): not gone, the cached copy keeps blocking its lamp.
        const auto model = model_drawn.find(ModelKey(e.indices, e.vertices));
        if (model != model_drawn.end() && frame - model->second < Rt::CachePolicy::GoneAge) {
            return false;
        }
        return draws != ps_draws.end() && 3 * draws->second[1] >= 2 * draws->second[0] &&
               Rt::BoxInView(e, camera, rows, GoneDistance);
    });
    const auto entries = policy.Entries();
    for (const u32 i : changed) {
        const auto& e = entries[i];
        e.gone ? ++gone_count : ++gone_back;
        if (gone_logged++ < MaxGoneLogged) {
            if (BbPtLog::Detailed()) {
                std::printf("RT cache: frame %llu entry %u %s: vs %08x ps %08x, %u tris, box (%.2f "
                            "%.2f %.2f)-(%.2f %.2f %.2f), last drawn %llu\n",
                            (unsigned long long)frame, i,
                            e.gone ? "gone (in view, not drawn)" : "drawn again", u32(e.key.shader),
                            u32(e.pixel_shader), e.indices / 3, e.min[0], e.min[1], e.min[2],
                            e.max[0], e.max[1], e.max[2], (unsigned long long)e.last_seen);
            }
        }
    }
    // Cleared by CachePolicy::Seen the frame they were drawn again (the same frame's second
    // TLAS build took them): logged here, counted with the others.
    for (const u32 i : policy.TakeDrawnAgain()) {
        ++gone_back;
        if (gone_logged++ < MaxGoneLogged && i < entries.size()) {
            const auto& e = entries[i];
            if (BbPtLog::Detailed()) {
                std::printf("RT cache: frame %llu entry %u drawn again (the same frame): vs %08x ps "
                            "%08x, %u tris, box (%.2f %.2f %.2f)-(%.2f %.2f %.2f)\n",
                            (unsigned long long)e.last_seen, i, u32(e.key.shader),
                            u32(e.pixel_shader), e.indices / 3, e.min[0], e.min[1], e.min[2],
                            e.max[0], e.max[1], e.max[2]);
            }
        }
    }
}

// Far LOD left under the detailed pieces (CachePolicy::UpdateSuperseded): not traced while the
// denser piece inside its box is drawn and it is not. Each change is logged (the first MaxLogged).
void RtGeometryCache::UpdateSuperseded() {
    const auto changed = policy.UpdateSuperseded(frame);
    constexpr u64 MaxLogged = 200;
    const auto entries = policy.Entries();
    for (const u32 i : changed) {
        const auto& e = entries[i];
        e.superseded ? ++superseded_count : ++superseded_back;
        if (superseded_logged++ >= MaxLogged) {
            continue;
        }
        if (!e.superseded) {
            if (BbPtLog::Detailed()) {
                std::printf("RT cache: frame %llu entry %u traced again (%s)\n",
                            (unsigned long long)frame, i,
                            e.last_seen == frame ? "drawn again" : "its replacement left");
            }
            continue;
        }
        const auto& by = entries[e.superseded_by];
        if (BbPtLog::Detailed()) {
            std::printf("RT cache: frame %llu entry %u superseded by entry %u: vs %08x ps %08x %u tris "
                        "box (%.1f %.1f %.1f)-(%.1f %.1f %.1f), last drawn %llu (undrawn %llu "
                        "frames%s); by vs %08x ps %08x %u tris box (%.1f %.1f %.1f)-(%.1f %.1f %.1f), "
                        "drawn since %llu\n",
                        (unsigned long long)frame, i, e.superseded_by, u32(e.key.shader),
                        u32(e.pixel_shader), e.indices / 3, e.min[0], e.min[1], e.min[2], e.max[0],
                        e.max[1], e.max[2], (unsigned long long)e.last_seen,
                        (unsigned long long)(frame - e.last_seen),
                        frame >= e.last_seen + Rt::CachePolicy::SupersededStaleAge ? ", stale" : "",
                        u32(by.key.shader), u32(by.pixel_shader), by.indices / 3, by.min[0],
                        by.min[1], by.min[2], by.max[0], by.max[1], by.max[2],
                        (unsigned long long)by.seen_since);
        }
    }
}

void RtGeometryCache::NoteNotInPicture(const std::vector<u32>& met, u64 since) {
    constexpr u64 MaxLogged = 200;
    const auto entries = policy.Entries();
    for (const u32 i : met) {
        if (i >= entries.size() || !policy.NotInPicture(i, frame, since)) {
            continue;
        }
        ++superseded_count;
        if (superseded_logged++ >= MaxLogged) {
            continue;
        }
        const auto& e = entries[i];
        if (BbPtLog::Detailed()) {
            std::printf("RT cache: frame %llu entry %u not in the picture (met in front of the "
                        "game's surface): vs %08x ps %08x %u tris box (%.1f %.1f %.1f)-(%.1f %.1f "
                        "%.1f), last drawn %llu (camera then %.1f %.1f %.1f at creation)\n",
                        (unsigned long long)frame, i, u32(e.key.shader), u32(e.pixel_shader),
                        e.indices / 3, e.min[0], e.min[1], e.min[2], e.max[0], e.max[1], e.max[2],
                        (unsigned long long)e.last_seen, e.capture_camera[0], e.capture_camera[1],
                        e.capture_camera[2]);
        }
    }
}

std::string RtGeometryCache::TakeShotReport() {
    const auto& s = policy.stats;
    const u32 entries = u32(policy.Entries().size());
    const std::array<u64, 6> counts{superseded_count, superseded_back, gone_count,
                                    gone_back,        alternatives_hidden, alternatives_shown};
    const auto d = [](u64 now, u64 then) { return (unsigned long long)(now - then); };
    const u64 frames = std::max<u64>(frame - shot_frame, 1);
    std::string out = fmt::format(
        "{} frames, {:.0f} draws a frame ({:.0f} known); entries {} ({:+d}), {} admitted, "
        "skipped {} unstable {} frame cap {} full {} invalid; {} evicted, {} slots reused; "
        "taken out {} superseded or not in the picture ({} back), {} gone ({} back), {} "
        "hidden alternatives ({} shown)",
        frames, double(s.draws - shot_stats.draws) / double(frames),
        double(s.known - shot_stats.known) / double(frames), entries,
        int(entries) - int(shot_entries), d(s.admitted, shot_stats.admitted),
        d(s.unstable, shot_stats.unstable), d(s.frame_cap, shot_stats.frame_cap),
        d(s.full, shot_stats.full), d(s.invalid, shot_stats.invalid),
        d(s.evicted, shot_stats.evicted), d(s.reused, shot_stats.reused),
        d(counts[0], shot_counts[0]), d(counts[1], shot_counts[1]), d(counts[2], shot_counts[2]),
        d(counts[3], shot_counts[3]), d(counts[4], shot_counts[4]), d(counts[5], shot_counts[5]));
    shot_stats = s;
    shot_counts = counts;
    shot_frame = frame;
    shot_entries = entries;
    return out;
}

void RtGeometryCache::ReadBounds() {
    auto entries = policy.Entries();
    std::erase_if(bounds_pending, [&](const BoundsPending& pending) {
        if (!scheduler.IsFree(pending.tick)) {
            return false;
        }
        auto& entry = entries[pending.entry];
        if (entry.evicted || entry.serial != pending.serial) {
            return true; // evicted (or its slot reused) while the bounds were in flight
        }
        const u32* box = bounds_mapped + size_t(pending.entry) * BoundsWords;
        for (int i = 0; i < 3; ++i) {
            entry.min[i] = FromOrdered(box[i]);
            entry.max[i] = FromOrdered(box[4 + i]);
        }
        entry.bounded = true;
        if (entry.alpha) {
            ReadShape(pending.entry, box);
        }
        entry.next_check = frame + RecheckDelay(entry, 0);
        // A moving object's part lies where the map files place the object: a capture that
        // matched by its size alone elsewhere is none (a small prop can match a far LOD's
        // size). Recaptured as what it is.
        if (entry.movable && !MovablePlaced(entry)) {
            not_movable.insert(entry.key);
            ++movable_rejected;
            if (movable_rejected_logged < MaxMovableLogged) {
                ++movable_rejected_logged;
                const auto* mesh = MovableEntry(entry);
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u (vs %08x, %u tris, box (%.1f %.1f %.1f)-(%.1f "
                                "%.1f %.1f)) has the size of %s mesh %u LOD %u but lies away from "
                                "its placements: not a moving object, recaptured\n",
                                pending.entry, u32(entry.key.shader), entry.indices / 3,
                                entry.min[0], entry.min[1], entry.min[2], entry.max[0],
                                entry.max[1], entry.max[2], mesh ? mesh->model.c_str() : "?",
                                mesh ? mesh->index : 0, mesh ? mesh->lod : 0);
                }
            }
            EvictEntry(pending.entry, scheduler.CurrentTick());
            return true;
        }
        // A twin (the same mesh at the same place under another key) folds into the entry
        // that was there first: one entry traced, drawn by both keys.
        if (const auto twin = policy.TwinOf(pending.entry)) {
            const Rt::DrawKey key = entry.key;
            EvictEntry(pending.entry, scheduler.CurrentTick());
            policy.Twin(key, *twin);
            if (twins_logged++ < MaxTwinsLogged) {
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u (vs %08x, %u tris) is entry %u's twin (vs %08x): "
                                "folded\n",
                                pending.entry, u32(key.shader), entry.indices / 3, *twin,
                                u32(entries[*twin].key.shader));
                }
            }
            return true;
        }
        policy.NoteBounded(pending.entry);
        return true;
    });
    // Re-captures: a cached entry whose geometry moved since its capture belongs to an animated
    // mesh (e.g. a character captured while it held still), whatever its key says.
    std::erase_if(rechecks_pending, [&](const RecheckPending& pending) {
        if (!scheduler.IsFree(pending.tick)) {
            return false;
        }
        recheck_busy[pending.slot] = false;
        auto& entry = entries[pending.entry];
        const u32* box = recheck_mapped + size_t(pending.slot) * BoundsWords;
        float moved = 0.0f, extent = 0.0f;
        for (int i = 0; i < 3; ++i) {
            moved = std::max(moved, std::abs(FromOrdered(box[i]) - entry.min[i]));
            moved = std::max(moved, std::abs(FromOrdered(box[4 + i]) - entry.max[i]));
            extent = std::max(extent, entry.max[i] - entry.min[i]);
        }
        // Alpha-tested character parts (MaybeAnimated, not a map piece's swaying foliage) take
        // the opaque tolerance: such a part moves less than the loose tolerance as the character
        // breathes, and would stay a frozen static entry.
        const bool loose = entry.alpha_tested && !(MaybeAnimated(entry) && !MapPieceShader(entry.key.shader));
        const float tolerance =
            loose ? RecheckTolerance + RecheckRelative * extent
                  : RecheckOpaqueTolerance + RecheckOpaqueRelative * extent;
        // A probe re-check wrote the clip depth's offset into the pads (box[7] != 0).
        if (s32(pending.entry) == probe_entry || box[7] != 0) {
            std::printf("RT probe mesh: entry %u (vs %08x, %u tris) re-captured: box (%.2f %.2f "
                        "%.2f)-(%.2f %.2f %.2f), cached (%.2f %.2f %.2f)-(%.2f %.2f %.2f), moved "
                        "%.3f m of %.3f allowed; clip z/w off the camera's projection %.6g to "
                        "%.6g; checks %u, created %llu frames ago\n",
                        pending.entry, u32(entry.key.shader), entry.indices / 3,
                        FromOrdered(box[0]), FromOrdered(box[1]), FromOrdered(box[2]),
                        FromOrdered(box[4]), FromOrdered(box[5]), FromOrdered(box[6]),
                        entry.min[0], entry.min[1], entry.min[2], entry.max[0], entry.max[1],
                        entry.max[2], moved, tolerance,
                        box[7] != 0 ? FromOrdered(box[3]) : 0.0f,
                        box[7] != 0 ? FromOrdered(box[7]) : 0.0f, entry.checks,
                        (unsigned long long)(frame - entry.created_frame));
        }
        if (entry.evicted || entry.serial != pending.serial) {
            return true; // a second re-check was in flight when the first evicted the entry,
                         // or the slot was reused: the box belongs to someone else now
        }
        if (entry.movable) {
            // A moving object's part follows by its refits: the re-capture only brings its box
            // up to date (the refit radius, the probes, the LOD rules read it). See-through glass
            // in the old box moved with it (TakeMovedBoxes: its draws are left out, never
            // refitted).
            std::array<float, 6> now{};
            for (int i = 0; i < 3; ++i) {
                now[i] = FromOrdered(box[i]);
                now[3 + i] = FromOrdered(box[4 + i]);
            }
            const bool valid = std::ranges::all_of(now, [](float v) { return std::isfinite(v); }) &&
                               now[0] <= now[3] && now[1] <= now[4] && now[2] <= now[5];
            if (valid && !(moved <= tolerance)) {
                ++movable_moved;
                if (movable_moved_logged < MaxMovableLogged) {
                    ++movable_moved_logged;
                    if (BbPtLog::Detailed()) {
                        std::printf("RT cache: entry %u (vs %08x, %u tris, part of a moving object) "
                                    "moved %.2f m: box (%.1f %.1f %.1f)-(%.1f %.1f %.1f) -> (%.1f %.1f "
                                    "%.1f)-(%.1f %.1f %.1f)\n",
                                    pending.entry, u32(entry.key.shader), entry.indices / 3, moved,
                                    entry.min[0], entry.min[1], entry.min[2], entry.max[0],
                                    entry.max[1], entry.max[2], now[0], now[1], now[2], now[3],
                                    now[4], now[5]);
                    }
                }
                moved_boxes.push_back({entry.min[0], entry.min[1], entry.min[2], entry.max[0],
                                       entry.max[1], entry.max[2]});
                for (int i = 0; i < 3; ++i) {
                    entry.min[i] = now[i];
                    entry.max[i] = now[3 + i];
                }
            }
            return true;
        }
        if (!(moved <= tolerance)) { // also catches NaN
            ++recheck_moved;
            // A moved re-capture is forgiven (evicted for a fresh capture) before the mesh is
            // condemned as animated: once for everything (one bad capture must not condemn a
            // static mesh), a few times for map pieces, whose moves are stale captures and key
            // collisions (CachePolicy::ForgiveMoved; 7620368b: paving and structure pieces).
            const u32 vs = u32(entry.key.shader);
            // GPU-placed (a door swung open): its key is the matrix's address, so the move is
            // real. Recaptured where it stands now, never condemned; one that keeps moving at
            // every look slows to MoveCooldown. Glass inside it moved too (TakeMovedBoxes). Not
            // character-like entries (MaybeAnimated): a character's garb is GPU-placed too, and
            // must be condemned and traced live, not recaptured as a statue at every look.
            if (entry.gpu_root && !MaybeAnimated(entry)) {
                policy.NoteMoved(entry.key, true);
                if (policy.ConsecutiveMoves(entry.key) < Rt::CachePolicy::MovedCondemnLimit ||
                    policy.AllowMovedRecapture(entry.key, frame)) {
                    ++gpu_moved;
                    if (gpu_moved <= MaxGpuMovedLogged) {
                        if (BbPtLog::Detailed()) {
                            std::printf("RT cache: entry %u (vs %08x, %u tris, box (%.1f %.1f %.1f)-"
                                        "(%.1f %.1f %.1f)) placed by the GPU moved %.2f m (%u straight "
                                        "re-checks): recaptured where it stands\n",
                                        pending.entry, vs, entry.indices / 3, entry.min[0],
                                        entry.min[1], entry.min[2], entry.max[0], entry.max[1],
                                        entry.max[2], moved, policy.ConsecutiveMoves(entry.key));
                        }
                    }
                    moved_boxes.push_back({entry.min[0], entry.min[1], entry.min[2],
                                           entry.max[0], entry.max[1], entry.max[2]});
                    EvictEntry(pending.entry, scheduler.CurrentTick());
                    return true;
                }
                entry.checks++;
                entry.next_check = frame + RecheckDelay(entry, entry.checks);
                return true;
            }
            const bool map_piece = MapPieceShader(entry.key.shader) || vs == 0x7620368bu;
            // A mesh found somewhere else at every look, with no clean re-check between, is
            // animated (a standing character breathes): condemned, its static copies dropped,
            // traced dynamically from now on. One bad capture re-checks clean after its
            // forgiveness recapture and resets the count; map pieces keep their own
            // forgiveness (key collisions move forever but must stay in the TLAS).
            if (policy.NoteMoved(entry.key, map_piece)) {
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u (vs %08x, %u tris) moved at %u straight "
                                "re-checks: animated, condemned (the standing shadow drops)\n",
                                pending.entry, vs, entry.indices / 3,
                                policy.ConsecutiveMoves(entry.key));
                }
                EvictEntry(pending.entry, scheduler.CurrentTick());
                return true;
            }
            if (policy.ForgiveMoved(entry.key, map_piece)) {
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u (vs %08x, %u tris, box (%.1f %.1f %.1f)-"
                                "(%.1f %.1f %.1f)) moved %.2f m since capture (%llu frames ago, "
                                "check %u): a stale capture, evicted for recapture\n",
                                pending.entry, vs, entry.indices / 3, entry.min[0], entry.min[1],
                                entry.min[2], entry.max[0], entry.max[1], entry.max[2], moved,
                                (unsigned long long)(frame - entry.created_frame), entry.checks + 1);
                }
                EvictEntry(pending.entry, scheduler.CurrentTick());
                return true;
            }
            // Forgiveness spent: still never condemned for a same-key move (a static mesh
            // condemned as animated blocks light only on frames the game draws it). A real
            // mover's key changes with its matrices and its entry just stops being drawn; this
            // one is recaptured slowly (CachePolicy::MoveCooldown), or kept as it is meanwhile.
            if (policy.AllowMovedRecapture(entry.key, frame)) {
                if (BbPtLog::Detailed()) {
                    std::printf("RT cache: entry %u (vs %08x, %u tris, box (%.1f %.1f %.1f)-"
                                "(%.1f %.1f %.1f)) moved %.2f m since capture (%llu frames ago, "
                                "check %u): forgiveness spent, recaptured on cooldown\n",
                                pending.entry, u32(entry.key.shader), entry.indices / 3,
                                entry.min[0], entry.min[1], entry.min[2], entry.max[0],
                                entry.max[1], entry.max[2], moved,
                                (unsigned long long)(frame - entry.created_frame),
                                entry.checks + 1);
                }
                EvictEntry(pending.entry, scheduler.CurrentTick());
                return true;
            }
            entry.checks++;
            entry.next_check = frame + RecheckDelay(entry, entry.checks);
            return true;
        }
        ++recheck_matched;
        policy.NoteRecheckMatched(entry.key);
        if (entry.probation) {
            ++probation_ended;
            policy.EndProbation(pending.entry);
        }
        if (!entry.alpha_tested) {
            recheck_max_matched = std::max(recheck_max_matched, moved);
        }
        entry.checks++;
        entry.next_check = frame + RecheckDelay(entry, entry.checks);
        return true;
    });
}

bool RtGeometryCache::LeafShapeRule() {
    static const bool on = [] {
        const char* value = std::getenv("BB_RT_LEAF_SHAPE");
        const bool off = value && value[0] == '0';
        if (off) {
            std::printf("RT leaf shape: BB_RT_LEAF_SHAPE=0: measured and logged, the rule is off\n");
        }
        return !off;
    }();
    return on;
}

// The leaf shape rule (docs/RT_SHADOWS.md, "Leaf shape"). Leaves, fences, far buildings' cut-out
// sheets and paper on floors share one alpha-tested map piece shader (ps 1c3953c6), but their
// geometry differs: leaf cards are 10 cm - 1 m, the sheets' triangles 1.5-6 m (meshes 24-135 m
// wide, of 100-2000 triangles).
void RtGeometryCache::ReadShape(u32 index, const u32* row) {
    auto& entry = policy.Entries()[index];
    s64 sum[8];
    std::memcpy(sum, row + ShapeWord, sizeof(sum));
    double v[8];
    for (int k = 0; k < 8; ++k) {
        v[k] = double(sum[k]) / ShapeScale;
    }
    const double area = v[0] + v[1] + v[2];
    auto& shape = entry.shape;
    shape = {};
    shape.measured = true;
    shape.area = float(area);
    if (area > 0.0) {
        const auto [high, low] = EigenRange(v[0], v[1], v[2], v[3], v[4], v[5]);
        shape.typical = float(v[6] / area);
        shape.big = float(v[7] / area);
        shape.flat = float(high / area);
        shape.spread = float(std::max(low, 0.0) / area);
        shape.up = float(v[1] / area);
    }
    shape.sheet = shape.big >= SheetShare;
    ++(shape.sheet ? shape_sheets : shape_others);
    // The shape still controls leaf classification when its per-mesh report is quiet.
    const bool rule = LeafShapeRule();
    if (!BbPtLog::Detailed() || shape_logged + shape_lines.size() >= MaxShapeLogged) {
        return;
    }
    const u32 instances = std::max(entry.key.instances, 1u);
    shape_lines.push_back(fmt::format(
        "RT leaf shape: entry {} (model {:08x} {:08x} {} {}, box x/y/z {:.1f} {:.1f} {:.1f} m): "
        "{:.1f} m^2 on {} triangles, typical triangle {:.3f} m^2, {:.0f}% of the area on "
        "triangles of {:.0f} m^2 or more; flat {:.2f}, spread {:.2f}, facing up {:.2f} -> {}{}",
        index, u32(entry.key.shader), u32(entry.pixel_shader), entry.indices / 3 / instances,
        entry.vertices / instances, entry.max[0] - entry.min[0], entry.max[1] - entry.min[1],
        entry.max[2] - entry.min[2], area, entry.indices / 3, shape.typical, 100.0 * shape.big,
        BigTriangle, shape.flat, shape.spread, shape.up,
        shape.sheet ? "a sheet: not a leaf" : "leaf-like", rule ? "" : " (rule off)"));
}
void RtGeometryCache::Recapture(u32 entry) {
    const auto entries = policy.Entries();
    if (entry < entries.size() && !entries[entry].evicted && !entries[entry].dynamic) {
        EvictEntry(entry, scheduler.CurrentTick());
    }
}

void RtGeometryCache::Drop(const char* reason) {
#ifndef BB_PT_PUBLIC
    alpha_retry_cancelled += alpha_retry_pending.size();
    alpha_retry_pending.clear();
#endif
    if (policy.Entries().empty() && captures.empty()) {
        return;
    }
    // Rare (loading screens): wait until nothing reads the arenas any more.
    scheduler.Finish();
    std::printf("RT cache: dropped %zu entries (%s)\n", policy.Entries().size(), reason);
    policy.Clear();
    captures.clear();
    bounds_pending.clear();
    rechecks_pending.clear();
    recheck_busy.fill(false);
    index_ranges = {};
    alpha_space.Clear();
    surface_space.Clear();
    tree_samples.clear();
    tree_match_frame = 0;
    for (auto& measures : tree_measures) {
        measures.clear();
    }
    held.clear();
    live_pose_spans.clear();
    live_pose_draws.clear();
    previous_live_pose_draws.clear();
    last_live_pose_arrival = 0;
    for (auto& measured : held_measures) {
        measured.poses.clear();
        measured.live_count = 0;
    }
    held_space.Clear();
    held_index_total = 0;
    cooling.clear();
    surface_cooling.clear();
    not_movable.clear();
    evict_kept_near = 0;
    static_programs.clear(); // nothing reads their rows after the Finish above
    ring.clear();
    ring_head = 0;
    ++generation;
#ifndef BB_PT_PUBLIC
    if (LayoutStatsEnabled()) {
        layout_stats.previous_vertices = layout_stats.previous_indices = 0;
        layout_stats.previous_frame = 0;
    }
#endif
    report_entries = 0;
}

// Under arena pressure (fullest arena over EvictHigh), entries not drawn for EvictAge frames
// leave the cache, farthest from the camera first, until the arenas are back under EvictLow.
// Entries within EvictKeepRadius stay unless the arenas are over EvictNearFill: off screen is
// not far away, and evicting what is behind the camera would make its shadows and bounce light
// flicker on every turn. An evicted key can come back as a fresh entry, its BLAS leaves
// the TLAS (RtAccel::RetireEvicted sees Entry::evicted), and its arena ranges cool until the
// GPU finished every frame recorded before the eviction (older frames' rays could still read
// them through the tables).
void RtGeometryCache::EvictStale() {
    const auto entries = policy.Entries();
    if (entries.empty() || !last_valid || frame % EvictInterval != 0) {
        return;
    }
    // The arenas as they will be once the cooling ranges are back. Entry slots count too: with
    // one entry per instance a long session fills them with areas left behind, and a full
    // table refuses every new capture.
    const auto& budget = policy.Limits();
    u64 indices = policy.UsedIndices(), alpha = alpha_space.Used(), surface = surface_space.Used();
    u64 slots = policy.UsedSlots() - cooling.size();
    for (const auto& cooled : cooling) {
        indices -= cooled.indices;
        alpha -= cooled.alpha_count;
        surface -= cooled.surface_count;
    }
    for (const auto& cooled : surface_cooling) {
        surface -= cooled.count;
    }
    // Surface texcoords are optional per entry (an entry without them still casts shadows, its
    // bounce light just loses its texture), so their pressure never evicts an entry: a stale
    // entry's rows are released on their own instead. No BLAS or merged cell is touched:
    // evictions for texcoords alone would rebuild cells and cause hitches.
    const auto fill = [&] {
        return std::max({double(indices) / double(budget.indices),
                         double(policy.UsedVertices()) / double(budget.vertices),
                         double(alpha) / double(AlphaVertices),
                         double(slots) / double(budget.entries)});
    };
    const auto surface_fill = [&] { return double(surface) / double(SurfaceVertices); };
    if (fill() <= EvictHigh && surface_fill() <= EvictHigh) {
        evict_kept_near = 0;
        return;
    }
    const std::array<float, 3> camera{last_camera[3], last_camera[7], last_camera[11]};
    const auto order = policy.EvictionCandidates(camera, frame, EvictAge, EvictAgeDynamic,
                                                 EvictMinAge, EvictKeepRadius);
    const size_t distant = order.entries.size() - order.nearby;
    evict_kept_near = order.nearby;
    const u64 tick = scheduler.CurrentTick();
    for (size_t n = 0; n < order.entries.size() && fill() > EvictLow; ++n) {
        if (n >= distant && fill() <= EvictNearFill) {
            break;
        }
        const u32 i = order.entries[n];
        auto& entry = entries[i];
        // A pending re-capture or bounds read still owns its slot; next pass.
        const auto pending = [i](const auto& item) { return item.entry == i; };
        if (std::ranges::any_of(rechecks_pending, pending) ||
            std::ranges::any_of(bounds_pending, pending)) {
            continue;
        }
        EvictEntry(i, tick);
        indices -= entry.indices;
        alpha -= entry.alpha ? entry.vertices : 0;
        surface -= entry.surface_count;
        --slots;
        if (n >= distant) {
            --evict_kept_near;
            ++evicted_near;
        }
    }
    // Surface trim: farthest stale entries lose their texcoords, nothing else changes.
#ifndef BB_PT_PUBLIC
    const bool keep_near_uv = BbSettings::Get().rt_debug_keep_near_uv.load();
    static thread_local int logged_keep_near_uv = -1;
    if (logged_keep_near_uv != int(keep_near_uv)) {
        logged_keep_near_uv = int(keep_near_uv);
        std::printf("RT cache: keep nearby surface textures %s\n", keep_near_uv ? "on" : "off");
    }
    size_t trimmed_near = 0, trimmed_far = 0;
#endif
    for (size_t n = 0; n < order.entries.size() && surface_fill() > EvictLow; ++n) {
#ifndef BB_PT_PUBLIC
        // Leave nearby ray-hit textures cached until their arena needs the space.
        if (keep_near_uv && n >= distant && surface_fill() <= EvictNearFill) {
            break;
        }
#endif
        const u32 i = order.entries[n];
        auto& entry = entries[i];
        if (entry.evicted || !entry.surface_count) {
            continue;
        }
        if (surface_table_mapped) {
            std::memset(surface_table_mapped + (1 + 2 * size_t(i)) * 4, 0, 32);
        }
        surface_cooling.push_back({entry.surface_offset, entry.surface_count, tick});
        surface -= entry.surface_count;
        ++surface_trimmed;
#ifndef BB_PT_PUBLIC
        ++(n >= distant ? trimmed_near : trimmed_far);
#endif
        entry.surface_offset = 0;
        entry.surface_count = 0;
    }
#ifndef BB_PT_PUBLIC
    static thread_local std::array<unsigned, 2> trim_reports{};
    auto& reports = trim_reports[keep_near_uv];
    if ((trimmed_near || trimmed_far) && reports < 16) {
        ++reports;
        std::printf("RT cache: surface trim frame %llu, keep nearby %s, %zu near, %zu far or inactive, "
                    "%.1f%% arena fill after cooling, %llu total trims\n",
                    (unsigned long long)frame, keep_near_uv ? "on" : "off", trimmed_near,
                    trimmed_far, 100.0 * surface_fill(), (unsigned long long)surface_trimmed);
    }
#endif
}

void RtGeometryCache::EvictEntry(u32 i, u64 tick) {
    const auto& entry = policy.Entries()[i];
    if (entry.evicted) {
        return; // a double eviction must not cool (and later return) the slot twice
    }
    policy.Evict(i);
    // The tables stop pointing at the ranges (rays in flight read zeros: "no data").
    if (alpha_table_mapped) {
        std::memset(alpha_table_mapped + (1 + size_t(i)) * 4, 0, 16);
    }
    if (surface_table_mapped) {
        std::memset(surface_table_mapped + (1 + 2 * size_t(i)) * 4, 0, 32);
    }
    // Alpha entries and moving objects' parts keep their positions in the alpha arena.
    const bool kept = entry.alpha || entry.movable;
    cooling.push_back({i, entry.serial, entry.index_offset, entry.indices,
                       kept ? entry.alpha_vertex_offset : 0, kept ? entry.vertices : 0,
                       entry.surface_offset, entry.surface_count, tick});
    // Its ring item, when the BLAS build never came: frees with the eviction.
    for (auto& item : ring) {
        if (item.entry == i && item.serial == entry.serial && !item.release_tick) {
            item.release_tick = tick;
        }
    }
    evicted_bytes += u64(entry.indices) * 4 + (kept ? u64(entry.vertices) * 16 : 0) +
                     u64(entry.surface_count) * 8;
}

const RtMovableObjects::Mesh* RtGeometryCache::MovableDraw(const DrawInfo& draw) const {
    if (movables.Empty()) {
        return nullptr;
    }
    return movables.Find(draw.key.index_count, draw.vertices.count);
}

const RtMovableObjects::Mesh* RtGeometryCache::MovableEntry(const Rt::Entry& entry) const {
    if (movables.Empty()) {
        return nullptr;
    }
    return movables.Find(entry.key.index_count, entry.vertices / std::max(1u, entry.key.instances));
}

bool RtGeometryCache::MovablePlaced(const Rt::Entry& entry) const {
    const auto* mesh = MovableEntry(entry);
    return mesh && entry.bounded && movables.Placed(*mesh, entry.min, entry.max);
}

void RtGeometryCache::SortMovables() {
    // Entries cached before the table came (a neighbour's parse is still running when its
    // draws arrive), or after it went (the setting off), are recaptured under the new verdict.
    u32 sorted = 0, movable_entries = 0;
    const auto entries = policy.Entries();
    for (u32 i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        if (entry.evicted || entry.dynamic) {
            continue;
        }
        const bool now = MovableEntry(entry) != nullptr && !not_movable.contains(entry.key) &&
                         (!entry.bounded || MovablePlaced(entry));
        movable_entries += now ? 1 : 0;
        if (now != entry.movable) {
            EvictEntry(i, scheduler.CurrentTick());
            ++sorted;
        }
    }
    std::printf("RT cache: moving objects' table changed: %u entries recaptured under the new "
                "verdict, %u entries are moving objects' parts\n",
                sorted, movable_entries);
}

void RtGeometryCache::ReleaseCooled() {
    while (!cooling.empty() && scheduler.IsFree(cooling.front().tick)) {
        const auto& cooled = cooling.front();
        policy.FreeIndices(cooled.index_offset, cooled.indices);
        if (cooled.alpha_count) {
            alpha_space.Free(cooled.alpha_offset, cooled.alpha_count);
        }
        if (cooled.surface_count) {
            surface_space.Free(cooled.surface_offset, cooled.surface_count);
        }
        // The slot is reusable: pending bounds/re-checks of the old entry drop on its serial,
        // and RtAccel retires the old BLAS when it sees the serial change.
        policy.ReturnSlot(cooled.entry);
        cooling.pop_front();
    }
    while (!surface_cooling.empty() && scheduler.IsFree(surface_cooling.front().tick)) {
        const auto& cooled = surface_cooling.front();
        surface_space.Free(cooled.offset, cooled.count);
        surface_cooling.pop_front();
    }
}

std::string RtGeometryCache::Describe(u32 entry) const {
    const auto entries = policy.Entries();
    if (entry >= entries.size()) {
        return fmt::format("entry {}: none", entry);
    }
    const auto& e = entries[entry];
    std::string flags;
    for (const auto& [set, name] : {std::pair{e.hidden, "hidden"}, {e.gone, "gone"},
                                    {e.superseded, "superseded"}, {e.dynamic, "dynamic"},
                                    {e.evicted, "evicted"}, {e.probation, "on probation"},
                                    {e.alpha_tested, "alpha-tested"},
                                    {e.movable, "part of a moving object (refitted)"}}) {
        if (set) {
            flags += fmt::format(", {}", name);
        }
    }
    if (e.shape.measured) {
        flags += fmt::format(", shape: typical triangle {:.3f} m^2, {:.0f}% on big ones, flat "
                             "{:.2f}, spread {:.2f}, facing up {:.2f} ({})",
                             e.shape.typical, 100.0 * e.shape.big, e.shape.flat, e.shape.spread,
                             e.shape.up, e.shape.sheet ? "a sheet: not a leaf" : "leaf-like");
    }
    return fmt::format("entry {}: vs {:08x} ps {:08x}, {} tris{}, box ({:.2f} {:.2f} {:.2f})-({:.2f} "
                       "{:.2f} {:.2f}); drawn {} frames ago, made {} ago (camera then {:.1f} {:.1f} "
                       "{:.1f}); key geometry {:x} indices {:x} base {} count {} placement {:016x} "
                       "instances {} first {}{}; tlas: {}",
                       entry, u32(e.key.shader), u32(e.pixel_shader), e.indices / 3, flags, e.min[0],
                       e.min[1], e.min[2], e.max[0], e.max[1], e.max[2], frame - e.last_seen,
                       frame - e.created_frame, e.capture_camera[0], e.capture_camera[1],
                       e.capture_camera[2], e.key.geometry, e.key.indices, e.key.base_vertex,
                       e.key.index_count, e.key.placement, e.key.instances, e.key.first_instance,
                       e.gpu_root ? fmt::format(", placed by the GPU (matrix at {:x})", e.gpu_root)
                                  : std::string{},
                       accel_status ? accel_status(entry) : std::string("unknown"));
}

std::string RtGeometryCache::DescribeAt(const std::array<float, 3>& point) const {
    // Flat pieces have paper-thin boxes: a little slack each side.
    constexpr float Pad = 0.3f;
    std::string out;
    std::string large_out;
    u32 found = 0, large_found = 0;
    const auto entries = policy.Entries();
    for (u32 i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!e.bounded || e.evicted) {
            continue;
        }
        bool inside = true;
        for (int k = 0; k < 3; ++k) {
            inside &= point[k] >= e.min[k] - Pad && point[k] <= e.max[k] + Pad;
        }
        if (!inside) {
            continue;
        }
        // A point in a hallway is inside the whole building's box too: only pieces the point
        // nearly touches tell which mesh the pixel shows. A surface can live in a
        // building-sized entry alone, though, so the big boxes are listed too, apart.
        const bool small = (e.max[0] - e.min[0]) * (e.max[1] - e.min[1]) * (e.max[2] - e.min[2]) <
                           64.0f;
        if (!small) {
            if (++large_found <= 4) {
                large_out += "\n  inside (large box): " + Describe(i);
            }
            continue;
        }
        if (++found > 6) {
            out += "\n  inside: more";
            break;
        }
        out += "\n  inside: " + Describe(i);
    }
    if (found == 0 && large_found == 0) {
        out = "\n  inside: no cache entry within 0.3 m of the point (never captured)";
    } else if (found == 0) {
        out = "\n  inside: no small cache entry within 0.3 m (the point is only in large boxes)";
    }
    // Animated alpha-tested draws captured live (their boxes from the conversion, FrameSlots
    // frames old; a part this young has none yet): the trace's other half, which the entries
    // above never show.
    u32 live_found = 0, live_unboxed = 0;
    for (const auto& [key, record] : live_alpha) {
        if (record.last_seen + FrameSlots + 1 < frame) {
            continue; // not drawn lately
        }
        if (!record.boxed) {
            ++live_unboxed;
            continue;
        }
        constexpr float LivePad = 0.5f; // a swaying mesh moves between the measure and now
        bool inside = true;
        for (int k = 0; k < 3; ++k) {
            inside &= point[k] >= record.min[k] - LivePad && point[k] <= record.max[k] + LivePad;
        }
        if (!inside) {
            continue;
        }
        if (++live_found > 4) {
            out += "\n  live alpha part: more";
            break;
        }
        out += fmt::format("\n  live alpha part: vs {:08x} ps {:08x}, {} tris x {}, drawn {} "
                           "frames ago, box ({:.2f} {:.2f} {:.2f})-({:.2f} {:.2f} {:.2f}), {:.1f} "
                           "m from the camera",
                           u32(key.shader), u32(record.pixel_shader), record.indices / 3,
                           record.instances, frame - record.last_seen, record.min[0],
                           record.min[1], record.min[2], record.max[0], record.max[1],
                           record.max[2], record.distance);
    }
    if (found == 0 && live_found == 0) {
        // Nothing holds the point: what did the capture policy turn away this frame?
        if (live_unboxed) {
            out += fmt::format("\n  live alpha parts not measured yet: {} (captured within the "
                               "last {} frames)",
                               live_unboxed, FrameSlots + 1);
        }
        if (frame_skips.empty()) {
            out += "\n  capture skips this frame: none";
        } else {
            // Grouped by model and reason.
            struct Group {
                SkippedDraw draw;
                u32 count;
            };
            std::vector<Group> groups;
            for (const auto& skip : frame_skips) {
                auto same = std::ranges::find_if(groups, [&](const Group& g) {
                    return g.draw.shader == skip.shader && g.draw.pixel_shader == skip.pixel_shader &&
                           g.draw.triangles == skip.triangles && g.draw.why == skip.why;
                });
                if (same != groups.end()) {
                    ++same->count;
                } else {
                    groups.push_back({skip, 1});
                }
            }
            out += fmt::format("\n  capture skips this frame: {} draws{}", frame_skips.size(),
                               frame_skips.size() >= MaxFrameSkips ? " or more" : "");
            u32 listed = 0;
            for (const Group& g : groups) {
                if (++listed > 8) {
                    out += fmt::format("\n    ... {} more kinds", groups.size() - 8);
                    break;
                }
                out += fmt::format("\n    vs {:08x} ps {:08x}, {} tris, {} vertices x {}{}: {}",
                                   u32(g.draw.shader), u32(g.draw.pixel_shader), g.draw.triangles,
                                   g.draw.vertices, g.draw.instances,
                                   g.count > 1 ? fmt::format(" ({} draws)", g.count) : "",
                                   g.draw.why);
            }
        }
    }
    return out + large_out;
}

std::string RtGeometryCache::DescribeRay(const std::array<float, 3>& origin,
                                         const std::array<float, 3>& dir) const {
    // Which cached boxes does the ray cross, hit or not? A shadow ray that met nothing
    // either crosses no box (the occluder has no entry) or crosses boxes without triangles
    // in its path (the entry is there but its mesh has a gap, or it is not in the TLAS;
    // the flags say which).
    std::vector<std::pair<float, u32>> crossed;
    const auto entries = policy.Entries();
    for (u32 i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!e.bounded || e.evicted) {
            continue;
        }
        float t0 = 0.05f, t1 = 500.0f;
        bool miss = false;
        for (int k = 0; k < 3; ++k) {
            if (std::abs(dir[k]) < 1e-6f) {
                if (origin[k] < e.min[k] || origin[k] > e.max[k]) {
                    miss = true;
                    break;
                }
                continue;
            }
            float a = (e.min[k] - origin[k]) / dir[k];
            float b = (e.max[k] - origin[k]) / dir[k];
            if (a > b) {
                std::swap(a, b);
            }
            t0 = std::max(t0, a);
            t1 = std::min(t1, b);
            if (t0 > t1) {
                miss = true;
                break;
            }
        }
        if (!miss) {
            crossed.emplace_back(t0, i);
        }
    }
    std::sort(crossed.begin(), crossed.end());
    std::string out = fmt::format("\n  ray ({:.2f} {:.2f} {:.2f}) from ({:.2f} {:.2f} {:.2f}): "
                                  "crosses {} boxes",
                                  dir[0], dir[1], dir[2], origin[0], origin[1], origin[2],
                                  crossed.size());
    for (size_t k = 0; k < std::min<size_t>(crossed.size(), 16); ++k) {
        out += fmt::format("\n  ray at {:.2f} m: {}", crossed[k].first,
                           Describe(crossed[k].second));
    }
    return out;
}

void RtGeometryCache::Report() {
    // Coarse pieces still traced beside the camera though long undrawn (a stale far LOD can
    // double every ray's cost): the stale rule's targets, and what it missed.
    if (BbPtLog::Detailed() && frame % 600 == 0 && last_valid) {
        constexpr float CoarseExtent = 30.0f, CoarseRange = 150.0f;
        const std::array<float, 3> camera{last_camera[3], last_camera[7], last_camera[11]};
        u32 count = 0, largest = 0;
        u64 triangles = 0;
        const auto entries = policy.Entries();
        for (u32 i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (e.evicted || !e.ready || !e.bounded || e.dynamic || e.superseded || e.hidden ||
                e.gone || frame < e.last_seen + Rt::CachePolicy::SupersededStaleAge) {
                continue;
            }
            const float extent = std::max({e.max[0] - e.min[0], e.max[1] - e.min[1],
                                           e.max[2] - e.min[2]});
            if (extent < CoarseExtent || Rt::BoxDistance(e, camera) > CoarseRange) {
                continue;
            }
            ++count;
            triangles += e.indices / 3;
            if (e.indices > entries[largest].indices || count == 1) {
                largest = i;
            }
        }
        if (count) {
            std::printf("RT cache: stale coarse pieces traced: %u entries, %llu triangles (box "
                        "over %.0f m, not drawn for %llu+ frames, within %.0f m of the camera); "
                        "the largest: %s\n",
                        count, (unsigned long long)triangles, double(CoarseExtent),
                        (unsigned long long)Rt::CachePolicy::SupersededStaleAge, double(CoarseRange),
                        Describe(largest).c_str());
        }
    }
    if (frame % 600 == 0 && (movable_admitted || movable_refits || movable_moved ||
                             movable_unplaced || movable_rejected)) {
        u32 live = 0;
        for (const auto& entry : policy.Entries()) {
            live += entry.movable && !entry.evicted && !entry.dynamic ? 1 : 0;
        }
        if (BbPtLog::Detailed()) {
            std::printf("RT cache: moving objects' parts: %u cached, %llu admitted, %llu refits "
                        "(%.1f a frame), %llu boxes moved, %llu cached like walls (alpha arena "
                        "full), %llu away from the placements (%zu keys known) in the last 600 "
                        "frames\n",
                        live, (unsigned long long)movable_admitted,
                        (unsigned long long)movable_refits, double(movable_refits) / 600.0,
                        (unsigned long long)movable_moved, (unsigned long long)movable_unplaced,
                        (unsigned long long)movable_rejected, not_movable.size());
        }
        movable_admitted = movable_refits = movable_moved = movable_unplaced = 0;
        movable_rejected = 0;
    }
    if (frame % 600 == 0 &&
        (dynamic_draws || dynamic_capped || dynamic_alpha || dynamic_alpha_draws || refit_count)) {
        std::printf("RT dynamic: last 600 frames %llu animated draws, %.0f triangles a frame; "
                    "%llu draws over the budget (%llu of them farther than the alpha parts "
                    "admitted nearest first), %llu alpha-tested with the alpha test, %llu "
                    "without; swaying foliage refitted: %.1f entries, %.0f triangles a frame; "
                    "vertices kept from the last frame (not finite) %u, inactive since the "
                    "build %u; %llu duplicate refits skipped\n",
                    (unsigned long long)dynamic_draws, double(dynamic_triangles) / 600.0,
                    (unsigned long long)dynamic_capped,
                    (unsigned long long)live_alpha_plan_refused,
                    (unsigned long long)dynamic_alpha_draws, (unsigned long long)dynamic_alpha,
                    double(refit_count) / 600.0, double(refit_total) / 600.0,
                    u32(refit_held_mapped()[0] - refit_held_last[0]),
                    u32(refit_held_mapped()[1] - refit_held_last[1]),
                    (unsigned long long)refit_duplicates);
        refit_held_last = {refit_held_mapped()[0], refit_held_mapped()[1]};
        std::printf("RT cache: capture slots: peak %u a frame of %u, %llu frames over %u (the "
                    "old ring's size), %llu animated draws left out with the ring full\n",
                    params_peak, ParamsPerFrame, (unsigned long long)params_frames_over,
                    StaticParamsPerFrame, (unsigned long long)params_refused);
        params_peak = 0;
        params_frames_over = params_refused = 0;
        if (held_world && (!held.empty() || held_appended || held_unheld || held_evicted ||
                           held_overflow)) {
            std::printf("RT held: %zu animated meshes held (%llu of %u vertices, %u of %u "
                        "indices); %.0f triangles a frame appended for culled meshes; %llu draws "
                        "not held (arena full), %llu culled copies evicted under pressure; %llu "
                        "over-budget draws traced from their held copy\n",
                        held.size(), (unsigned long long)held_space.Used(), HeldVertices,
                        held_index_total, HeldIndices, double(held_appended) / 600.0,
                        (unsigned long long)held_unheld, (unsigned long long)held_evicted,
                        (unsigned long long)held_overflow);
            if (held_bounds && held_bounds_diagnostics) {
                const auto extreme = [](const HeldExtreme& e) {
                    return fmt::format("{:.1f} m (vs {:08x} ps {:08x}, {} vertices, at ({:.0f} "
                                       "{:.0f} {:.0f}), {})",
                                       e.value, e.copy.shader, e.copy.pixel_shader,
                                       e.copy.vertices, e.box[0], e.box[1], e.box[2],
                                       HeldOrigin(e.copy.culled));
                };
                std::printf("RT held bounds: %llu copies measured (%.1f a frame), %llu wider than "
                            "%.0f m, %llu with triangles over %.0f m (%.1f such triangles a "
                            "frame); widest %s; longest edge %s\n",
                            (unsigned long long)held_measured, double(held_measured) / 600.0,
                            (unsigned long long)held_wide, HeldWideCopy,
                            (unsigned long long)held_long_copies, HeldLongEdge,
                            double(held_long_triangles) / 600.0, extreme(held_widest).c_str(),
                            extreme(held_longest).c_str());
                held_measured = held_wide = held_long_copies = held_long_triangles = 0;
                held_widest = {};
                held_longest = {};
                held_big_logged = 0;
            }
            held_appended = 0;
            held_unheld = 0;
            held_evicted = 0;
            held_evict_logged = 0;
            held_overflow = 0;
        }
        if (BbPtLog::Detailed()) {
            std::printf("RT dynamic: textures at ray hits for %llu draws (%llu with a blended layer, "
                        "%llu of them left out); without:",
                        (unsigned long long)dynamic_textured, (unsigned long long)dynamic_overlay,
                        (unsigned long long)dynamic_overlay_left);
        }
        if (BbPtLog::Detailed()) {
            for (const auto& [ps, draws] : dynamic_untextured) {
                std::printf(" ps %08x %llu", u32(ps), (unsigned long long)draws);
            }
            std::printf("\n");
            for (const auto& s : dynamic_seen) {
                std::printf("  ps %08x layer %u tint (%.3f %.3f %.3f) blended layer %d weight %.3f: "
                            "%llu draws\n",
                            u32(s.ps), s.layer, s.tint[0], s.tint[1], s.tint[2],
                            s.overlay_layer == ~0u ? -1 : int(s.overlay_layer), s.overlay,
                            (unsigned long long)s.draws);
            }
        }
        if (BbPtLog::Detailed()) {
            std::printf("RT dynamic: %llu alpha-tested draws with their colour at hits; albedo "
                        "programs: %llu draws, %llu alpha-tested, %llu alpha-tested left out "
                        "(inputs); %llu alpha-tested draws of swaying map foliage\n",
                        (unsigned long long)dynamic_alpha_coloured,
                        (unsigned long long)dynamic_programs,
                        (unsigned long long)dynamic_alpha_programs,
                        (unsigned long long)dynamic_program_inputs,
                        (unsigned long long)dynamic_alpha_leaves);
        }
        dynamic_alpha_coloured = dynamic_programs = dynamic_alpha_programs = 0;
        dynamic_alpha_leaves = 0;
        dynamic_program_inputs = 0;
        dynamic_textured = dynamic_overlay = dynamic_overlay_left = 0;
        dynamic_untextured.clear();
        dynamic_seen.clear();
        dynamic_draws = dynamic_triangles = dynamic_capped = dynamic_alpha = 0;
        live_alpha_plan_refused = 0;
        dynamic_alpha_draws = 0;
        refit_count = refit_total = 0;
    }
    const u32 entries = u32(policy.Entries().size());
    const bool changed_activity = active != report_active;
    if (!changed_activity && (frame % 120 != 0 || entries == report_entries)) {
        return;
    }
    report_active = active;
    if (changed_activity) {
        std::printf("RT cache: %s (map %u)\n", active ? "active" : "inactive", map);
    }
    if (entries != report_entries) {
        u64 triangles = 0;
        for (const auto& entry : policy.Entries()) {
            triangles += entry.evicted ? 0 : entry.indices / 3;
        }
        const auto& s = policy.stats;
        std::printf("RT cache: %u entries (+%u), %llu triangles live, %.1f MiB world + %.1f MiB "
                    "indices; draws %llu known %llu, skipped: %llu unstable, %llu frame cap, "
                    "%llu full, %llu invalid; evicted %llu (%llu within %.0f m; %.1f MiB back, "
                    "%zu cooling), %u stale kept near; slots %u of %u used, %llu reused\n",
                    entries, entries - report_entries, (unsigned long long)triangles,
                    double(policy.UsedVertices() * BytesPerWorld) / (1 << 20),
                    double(policy.UsedIndices() * 4) / (1 << 20), (unsigned long long)s.draws,
                    (unsigned long long)s.known, (unsigned long long)s.unstable,
                    (unsigned long long)s.frame_cap,
                    (unsigned long long)s.full, (unsigned long long)s.invalid,
                    (unsigned long long)s.evicted, (unsigned long long)evicted_near,
                    double(EvictKeepRadius), double(evicted_bytes) / (1 << 20), cooling.size(),
                    evict_kept_near, policy.UsedSlots(), policy.Limits().entries,
                    (unsigned long long)s.reused);
        report_entries = entries;
        const bool leaf_shape_rule = LeafShapeRule();
        if (BbPtLog::Detailed() || DrawProbes()) {
            std::printf("RT cache: %llu alpha-tested entries with the alpha test (%.1f MiB of alpha "
                        "vertices), %llu without (budget); world ring %zu entries waiting for their "
                        "build, %llu captures put off (ring full); leaf shape: %llu sheets (not "
                        "leaves%s), %llu leaf-like\n",
                        (unsigned long long)alpha_entries,
                        double(alpha_space.Used() * BytesPerAlphaVertex) / (1 << 20),
                        (unsigned long long)alpha_full, ring.size(), (unsigned long long)ring_waits,
                        (unsigned long long)shape_sheets, leaf_shape_rule ? "" : ", rule off",
                        (unsigned long long)shape_others);
#ifndef BB_PT_PUBLIC
            std::printf("RT cache: supported cutout fallback totals: shared cap %llu, oversize %llu, "
                        "resources %llu, persistent arena %llu; extra movable-storage admissions "
                        "%llu\n",
                        (unsigned long long)alpha_cap_transient,
                        (unsigned long long)alpha_cap_oversize,
                        (unsigned long long)alpha_cap_resource,
                        (unsigned long long)alpha_cap_arena,
                        (unsigned long long)alpha_cap_movable);
            std::printf("RT cache: retry cutout capture %s: started %llu, pending %zu, recovered "
                        "%llu, timed out %llu, other fallbacks %llu, expired unseen %llu, expired "
                        "after redraw %llu, cancelled %llu, table full (attempts) %llu\n",
                        retry_alpha ? "on" : "off", (unsigned long long)alpha_retry_started,
                        alpha_retry_pending.size(), (unsigned long long)alpha_retry_recovered,
                        (unsigned long long)alpha_retry_timed_out,
                        (unsigned long long)alpha_retry_other_fallback,
                        (unsigned long long)alpha_retry_unseen, (unsigned long long)alpha_retry_expired,
                        (unsigned long long)alpha_retry_cancelled,
                        (unsigned long long)alpha_retry_full);
#endif
            std::printf("RT cache: %llu entries with textures at ray hits (%.1f MiB of texture "
                        "coordinates), %llu without (budget), %llu captures put off (capture full), "
                        "%llu trimmed (arena pressure); "
                        "albedo programs: %llu entries, %zu distinct, %llu without (budget)\n",
                        (unsigned long long)surface_entries,
                        double(surface_space.Used() * BytesPerSurfaceVertex) / (1 << 20),
                        (unsigned long long)surface_full, (unsigned long long)surface_deferred,
                        (unsigned long long)surface_trimmed,
                        (unsigned long long)surface_programs, static_programs.size(),
                        (unsigned long long)surface_programs_full);
            std::printf("RT cache: %llu alpha-tested entries with their colour at hits, %llu with a "
                        "colour at other coordinates than the alpha test's (left out)\n",
                        (unsigned long long)alpha_coloured, (unsigned long long)alpha_coords_differ);
            // Frozen copies probe (floating faces in mirrors): static entries drawn with a pixel
            // shader of animated draws, with their keys, box, created and last drawn frame.
            u32 frozen = 0;
            for (const auto& e : policy.Entries()) {
                if (e.dynamic || std::find(dynamic_pixel_shaders.begin(), dynamic_pixel_shaders.end(),
                                           e.pixel_shader) == dynamic_pixel_shaders.end()) {
                    continue;
                }
                if (frozen++ < 40 && DrawProbes()) {
                    std::printf("RT cache: static entry with a character pixel shader: vs %08x ps "
                                "%08x %u tris%s, geometry %016llx indices %llx placement %016llx, "
                                "box (%.2f %.2f %.2f)-(%.2f %.2f %.2f), created %llu, last drawn "
                                "%llu, %u checks\n",
                                u32(e.key.shader), u32(e.pixel_shader), e.indices / 3,
                                e.alpha ? " alpha" : "", (unsigned long long)e.key.geometry,
                                (unsigned long long)e.key.indices, (unsigned long long)e.key.placement,
                                e.min[0], e.min[1], e.min[2], e.max[0], e.max[1], e.max[2],
                                (unsigned long long)e.created_frame, (unsigned long long)e.last_seen,
                                e.checks);
                }
            }
            std::printf("RT cache: %u static entries with a pixel shader of animated draws\n", frozen);
            // Static entries that look like character parts (MaybeAnimated): frozen copies would
            // show in mirrors. Box, created / last drawn frame, re-checks, alpha.
            u32 shown = 0, count = 0;
            for (const auto& e : policy.Entries()) {
                if (e.dynamic || !MaybeAnimated(e)) {
                    continue;
                }
                ++count;
                if (shown++ < 24 && DrawProbes()) {
                    std::printf("RT cache: character-like entry vs %08x ps %08x %u tris%s, box "
                                "(%.2f %.2f %.2f)-(%.2f %.2f %.2f), created %llu, last drawn %llu, "
                                "%u checks\n",
                                u32(e.key.shader), u32(e.pixel_shader), e.indices / 3,
                                e.alpha ? " alpha" : (e.alpha_tested ? " alpha-tested" : ""),
                                e.min[0], e.min[1], e.min[2], e.max[0], e.max[1], e.max[2],
                                (unsigned long long)e.created_frame, (unsigned long long)e.last_seen,
                                e.checks);
                }
            }
            std::printf("RT cache: %u character-like static entries (frame %llu)\n", count,
                        (unsigned long long)frame);
            u32 on_probation = 0;
            for (const auto& e : policy.Entries()) {
                on_probation += e.probation && !e.dynamic && !e.evicted;
            }
            std::printf("RT cache: %u meshes seen animating (their entries are not traced); "
                        "re-captures: %llu matched (opaque up to %.1f mm), %llu moved; character-like "
                        "entries on probation (not traced) %u now, %llu passed since the start\n",
                        policy.DynamicMeshes(), (unsigned long long)recheck_matched,
                        recheck_max_matched * 1000.0f, (unsigned long long)recheck_moved, on_probation,
                        (unsigned long long)probation_ended);
            u32 gpu_placed = 0;
            for (const auto& e : policy.Entries()) {
                gpu_placed += e.gpu_root && !e.dynamic && !e.evicted;
            }
            std::printf("RT cache: %u entries placed by the GPU (keyed by their matrix's address); "
                        "fast re-checks within %.0f m: %llu, %llu found moved and recaptured\n",
                        gpu_placed, double(GpuCheckRadius), (unsigned long long)gpu_checks,
                        (unsigned long long)gpu_moved);
            u32 hidden = 0, gone = 0, superseded = 0;
            for (const auto& e : policy.Entries()) {
                hidden += e.hidden ? 1 : 0;
                gone += e.gone ? 1 : 0;
                superseded += e.superseded ? 1 : 0;
            }
            std::printf("RT cache: alternatives (LOD swaps, reloads): %zu pairs, %u entries hidden "
                        "now; %llu hidden, %llu shown again since the start; twins folded %llu "
                        "(%zu keys now; counted in evicted); broken props gone %u now (%llu gone, "
                        "%llu drawn again since the start); far LOD superseded %u now (%llu "
                        "superseded, %llu traced again since the start)\n",
                        policy.Alternatives(), hidden, (unsigned long long)alternatives_hidden,
                        (unsigned long long)alternatives_shown, (unsigned long long)policy.Twins(),
                        policy.TwinKeys(), gone, (unsigned long long)gone_count,
                        (unsigned long long)gone_back, superseded,
                        (unsigned long long)superseded_count, (unsigned long long)superseded_back);
        }
        // LOD pairs compare every entry with every other: tens of millions of box tests at
        // 10-16 k entries, a pause of a few hundred ms each report. Only on request.
        static const bool lod_report = [] {
            const char* env = std::getenv("BB_RT_LOD_REPORT");
            return env && env[0] == '1';
        }();
        if (!lod_report) {
            return;
        }
        const auto lod = policy.Lod(0.9, 60);
        std::printf("RT cache: LOD pairs %u among %u bounded entries, %llu later triangles",
                    lod.pairs, lod.bounded, (unsigned long long)lod.later_triangles);
        // Examples: vs/geometry/index identity, triangles and creation frame of both, the box.
        for (const auto& [a, b] : lod.examples) {
            const auto& ea = policy.Entries()[a];
            const auto& eb = policy.Entries()[b];
            std::printf("\n  [vs %08x geo %08x idx %llx %u tris @%llu] ~ [vs %08x geo %08x idx %llx "
                        "%u tris @%llu] box (%.1f %.1f %.1f)-(%.1f %.1f %.1f)",
                        u32(ea.key.shader), u32(ea.key.geometry),
                        (unsigned long long)ea.key.indices, ea.indices / 3,
                        (unsigned long long)ea.created_frame, u32(eb.key.shader),
                        u32(eb.key.geometry), (unsigned long long)eb.key.indices, eb.indices / 3,
                        (unsigned long long)eb.created_frame, ea.min[0], ea.min[1], ea.min[2],
                        ea.max[0], ea.max[1], ea.max[2]);
        }
        std::printf("\n");
    }
}

} // namespace Vulkan
