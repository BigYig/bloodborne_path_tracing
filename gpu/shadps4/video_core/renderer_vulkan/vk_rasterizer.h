// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_bind_helper.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_constant_ring.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_object_motion.h"
#include "video_core/renderer_vulkan/rt_accel.h"
#include "video_core/renderer_vulkan/rt_alpha_textures.h"
#include "video_core/renderer_vulkan/rt_debug_view.h"
#include "video_core/renderer_vulkan/rt_albedo_textures.h"
#include "video_core/renderer_vulkan/rt_baked.h"
#include "video_core/renderer_vulkan/rt_bounce.h"
#include "video_core/renderer_vulkan/rt_foliage.h"
#include "video_core/renderer_vulkan/rt_rr_guides.h"
#include "video_core/renderer_vulkan/rt_area_fog.h"
#include "video_core/renderer_vulkan/rt_area_lights.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"
#include "video_core/renderer_vulkan/rt_mesh_marks.h"
#include "video_core/renderer_vulkan/rt_sky_marks.h"
#include "video_core/renderer_vulkan/rt_sun_marks.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_indirect_guard.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class GraphicsPipeline;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    /// bbport: the queue of the dispatch being recorded (0 graphics, others compute), for log lines.
    s32 CsQueue() const;
    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] TemporalUpscaler& GetUpscaler() noexcept {
        return *upscaler;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0, const PreparedDraw* prepared = nullptr);

    /// bbport: draw preparation workers (vk_draw_prep.h), fed and consumed by Liverpool.
    DrawPreparation& GetDrawPreparation() {
        return *draw_prep;
    }
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// GPU thread, before a write the guest can observe (see Scheduler::WaitHostCopies).
    void WaitHostCopies() {
        DrainDrawPipe();
        scheduler.WaitHostCopies();
    }

    /// bbport: GPU command thread: waits until the draw recording thread has recorded every
    /// draw handed to it (vk_draw_pipe.h); no-op on other threads.
    /// `line`/`function`: the caller, for the statistics of where stage A waits.
    void DrainDrawPipe(u32 reason = DrawPipe::ReasonRasterizer, u32 line = __builtin_LINE(),
                       const char* function = __builtin_FUNCTION());
    /// Runs `task(rasterizer, copy of data)` in order with the draws: on the draw recording
    /// thread while the draw pipeline is in use (PipelinedTasks), else here after a drain.
    using OrderedTask = void (*)(Rasterizer& rasterizer, const u8* data);
    /// Returns true when the task was handed to the recording thread (not run yet).
    bool RunInOrder(OrderedTask task, const void* data, u32 size,
                    u64 toggle = BbToggle::PipelinedTasks);
    /// Stage A: the draw pipe position after the last handed-over packet, and whether the
    /// recording thread has run everything before a position.
    [[nodiscard]] u64 DrawPipeHead() const {
        return draw_pipe ? draw_pipe->Head() : 0;
    }
    [[nodiscard]] bool DrawPipeReached(u64 position) const {
        return !draw_pipe || draw_pipe->Reached(position);
    }
    /// Stage A: no draws waiting for the recording thread.
    [[nodiscard]] bool DrawPipeIdle() const {
        return !draw_pipe || draw_pipe->Idle();
    }
    /// Stage A, end of a submission: its prepared draws stay alive until the recording thread
    /// has recorded them (instead of a drain).
    void RetireSubmission();
    /// Stage A: guest memory the recording thread will write for work handed to it (storage
    /// buffers, DMA, WriteData, fences); constants overlapping it are bound there, not copied here.
    void NotePendingGpuWrite(VAddr address, u64 size);
    /// Before a guest-visible write: fences deferred earlier are written first.
    void WaitDeferredSignals() {
        scheduler.WaitDeferredSignals();
    }
    /// Runs `signal` after the guest memory copies issued so far, without waiting here.
    void SignalAfterHostCopies(std::function<void()> signal) {
        scheduler.SignalAfterHostCopies(std::move(signal));
    }
    /// The GPU command thread or the draw recording thread (fault handling runs inline there).
    bool IsGpuSideThread() const;
    bool IsGpuSideThreadId(u32 tid) const;
    /// A guest write hit a protected page.
    bool OnWriteFault(VAddr addr, bool assume_locks);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    void ProcessDownloadImages();
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    /// bbport: BB_EARLY_SUBMIT=1: the frame's work goes to the GPU in parts while it is
    /// recorded, so the GPU starts drawing before the frame is complete (less latency).
    void MaybeSubmitEarly();
    void OnSubmit();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
#if defined(__linux__) || defined(_WIN32)
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    RenderState BeginRenderingFull(const GraphicsPipeline* pipeline);
    /// target_scale for the current draw of a pass into the upscaler's output-size images (ui_pass):
    /// with Sharp UI recomputed for every draw, also those the render state memo continues the pass
    /// with, since the game's UI pass sets a viewport per picture.
    void UpdateUiTransform();
    /// bbport: a draw continuing the open render pass with the same inputs gets the same render
    /// state (RenderStateMemo); nothing can have broken the pass in between (barriers, copies and
    /// dispatches end it).
    struct BeginSignature {
        std::array<VideoCore::ImageId, AmdGpu::NUM_COLOR_BUFFERS + 1> ids{};
        std::array<VideoCore::ImageViewInfo, AmdGpu::NUM_COLOR_BUFFERS + 1> views{};
        u32 mrt_mask = 0;
        u32 num_samples = 0;
        std::array<u8, AmdGpu::NUM_COLOR_BUFFERS> color_samples{};
        bool motion = false;
        bool scene_started = false;
        bool raster_scaling = false;
        u64 upscaler_state = 0;
        u64 generation = 0;
        u32 depth_control = 0;
        bool depth_valid = false;
        bool stencil_valid = false;
        bool operator==(const BeginSignature&) const = default;
    };
    BeginSignature MakeBeginSignature(const GraphicsPipeline* pipeline) const;
    struct BeginMemo {
        bool valid = false;
        BeginSignature signature;
        RenderState state;
        u32 scene_size = 0;
        std::array<float, 2> target_scale{};
    } begin_memo;
    u64 begin_memo_hits = 0, begin_memo_misses = 0;
    void Resolve();
    /// Called at the upscale's trigger (TemporalUpscaler::SceneFinished), before the upscale.
    /// Runs the RT passes over the finished HDR picture: the volumetric fog, then the capture.
    void OnSceneFinished();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                            bool full_water_color = false) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline, bool full_water_color) const;

    bool FilterDraw();
    bool FilterDrawPasses() const;
    /// Everything of a direct draw after the pipeline selection (GPU thread or stage B).
    void DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                    bool is_indexed, u32 index_offset);
    static bool DrawPipeWanted();
    bool UseDrawPipe() const;
    bool OnStageA() const;
    /// Arguments of an indirect draw: `args` holds `max_count` commands `stride` apart.
    struct IndirectDraw {
        VAddr args;
        VAddr count; ///< the draw count, or 0 for max_count draws
        u32 stride;
        u32 max_count;
    };
    /// Everything of an indirect draw after the pipeline selection (GPU thread or stage B).
    void DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                            const IndirectDraw& indirect);
    /// Everything of an indirect dispatch after the pipeline selection.
    void DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr args, u32 size);
    /// Hands a draw (or, with `cs`, a dispatch) to the recording thread.
    void PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared, bool is_indexed,
                  u32 index_offset, const AmdGpu::ComputeProgram* cs = nullptr,
                  const IndirectDraw* indirect = nullptr);
    /// Everything of a direct dispatch after the pipeline selection (GPU thread or stage B).
    void DispatchRecord(const ComputePipeline* pipeline);
    /// The compute registers of the dispatch being recorded.
    const AmdGpu::ComputeProgram& CsRegs() const;
    static void RunDrawPacket(void* rasterizer, const u8* packet, u32 size);
    struct RingBinding;
    void CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                             boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out);
    void PrintPipeStats();
    /// The registers of the draw being recorded: stage B's copy there, else Liverpool's.
    const AmdGpu::Regs& Regs() const;
    AmdGpu::CbDbExtent CbExtent(u32 index) const;
    AmdGpu::CbDbExtent DbExtent() const;

    void BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                     Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data, u32& write_index);
    /// `on_helper`: run by the texture binding helper; out-of-date images are not refreshed.
    void BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
                      bool on_helper = false);
    bool BindResources(const Pipeline* pipeline);
    void BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index);
    /// bbport: a stage's resolved textures remembered by its prepared T# hashes
    /// (TextureSetMemo): a hit only redoes the per-draw effects (binding flags, transitions).
    struct TextureSetEntry {
        VideoCore::ImageId id{}; ///< after the depth redirect; null descriptor when invalid
        vk::ImageView view;
        const void* backing = nullptr;
        VideoCore::SubresourceRange range;
        bool proxy = false; ///< sampled from the scene proxy (view: SampleProxy on each use)
    };
    struct TextureSet {
        u64 key = 0;
        const Shader::Info* stage = nullptr;
        u64 generation = ~0ull;
        u64 scene_generation = 0; ///< SceneTargets::Generation of the proxy views
        u32 count = 0;
        static constexpr u32 MaxImages = 16; ///< larger sets are not memoized
        std::array<u64, MaxImages> hashes{};
        std::array<TextureSetEntry, MaxImages> entries{};
    };
    std::array<TextureSet, 32768> texture_sets{};
    u64 texture_set_hits = 0, texture_set_misses = 0;
    std::array<u64, 4> texture_set_why{}; ///< misses: other key, generation, image check, new
    /// Returns true when the stage's images were bound from the memo.
    bool BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                             u32 first_image_idx, bool& barrier, TextureSet*& slot);
    /// The prepared sharps of `stage` in the current prepared draw, if they fit it.
    const PreparedStage* FindPreparedStage(const Shader::Info& stage) const;
    /// Whether the helper may bind textures for this pipeline at all (fixed descriptor layout,
    /// no storage writes that invalidate cached images).
    bool HelperEligible(const Pipeline* pipeline) const;
    /// Whether every texture of `stage` takes the memoized path without refreshing, creating or
    /// redirecting anything that records commands or touches the buffer cache.
    bool TexturesBindableOnHelper(const Shader::Info& stage, const PreparedStage* prepared);
    static void RunTextureTask(void* rasterizer);
    static void JoinBindHelper(void* rasterizer);

    /// Display pass: counts the frame (BbStats::gpu_frames) and, with BB_BUFFER_STATS, the lag.
    void NoteFrameStart();
    /// Frame capture logs one line per depth-only draw and each distinct 864-byte constant buffer
    /// in full.
    void ShadowResearchNote(const GraphicsPipeline* pipeline, bool is_indexed, u32 index_offset);
    /// RT geometry cache: keys the current draw and requests its capture.
    void RtCaptureDraw(const GraphicsPipeline* pipeline, u32 index_offset);
    void NoteRtConstants(const Shader::Info& stage, const float* constants) {
        if (rt_draw && stage.sw_stage == Shader::SwStage::Vertex) {
            if (rt_forward_pane_draw) {
                std::memcpy(rt_forward_pane_constants.data(), constants,
                            sizeof(rt_forward_pane_constants));
                rt_constants_valid = true;
                return;
            }
            std::memcpy(rt_constants.data(), constants, sizeof(rt_constants));
            rt_constants_valid = true;
            rt_sun = {constants[80], constants[81], constants[82]};
            rt_sun_valid = true;
        }
    }
    bool rt_gbuffer = false; ///< G-buffer draw while the RT cache is active (skip statistics)
    Rt::SkipStats rt_skips;
    /// Animated G-buffer draws (dynamic or unstable in the RT scene) against the object motion
    /// vectors they got (BB_FRAME_STATS; ReportRtMotionCover). Key: vertex shader, bit 63
    /// unstable, bit 62 alpha-tested. Draws and triangles are counted in three bins: no motion
    /// variant (the selection rule left the shader out), a variant but no vectors this draw
    /// (palette unchanged, or no room), vectors.
    struct RtMotionCover {
        std::array<u64, 3> draws{}, triangles{};
    };
    std::unordered_map<u64, RtMotionCover> rt_motion_cover;
    /// Small-skeleton draws that the palette gate (Motion::History::Moving) calls still but the
    /// RT scene traces as animated, by a hash of the draw's identity, with the frame last seen
    /// so. They skip the gate for MotionAnimatedFrames frames. `motion_still`: this draw's hash
    /// when the gate called it still.
    static constexpr u64 MotionAnimatedFrames = 8;
    std::unordered_map<u64, u64> motion_animated;
    u64 motion_still = 0;
    /// Alpha-tested G-buffer draws by pixel shader: AlphaTested = RtAlphaAnalysisPass
    /// understood its alpha test, AlphaToMask = not (docs/RT_SHADOWS.md, "Foliage that lets
    /// light through").
    Rt::SkipStats rt_alpha_shaders;
    /// Group G-buffer draws by pixel shader and track distinct albedo textures by image sharp.
    /// AlphaTested counts draws with reconstructed albedo and AlphaToMask counts the rest.
    Rt::SkipStats rt_albedo_shaders;
    struct RtAlbedoTexture {
        u32 width = 0, height = 0, levels = 0, data_format = 0, num_format = 0;
        u64 draws = 0;
    };
    std::unordered_map<u64, RtAlbedoTexture> rt_albedo_textures;
    void RtNoteAlbedo(const Shader::Info* fs, u64 triangles);
    void NoteRtSkip(const GraphicsPipeline* pipeline, Rt::Skip reason);
    void RtInstancePlacements(const GraphicsPipeline* pipeline, const Shader::Info& vs,
                              u32 instances, u32 first_instance, Motion::VertexRange range,
                              std::vector<u64>& out,
                              std::vector<std::array<float, 3>>* positions = nullptr);
    std::optional<u32> RtMaxBone(const GraphicsPipeline* pipeline, const Shader::Info& vs,
                                 Motion::VertexRange range);
    std::unordered_map<u64, std::optional<u32>> rt_max_bones; ///< RtMaxBone, by stream and range
    u32 rt_max_bones_load = 0; ///< runtime_map_loads when rt_max_bones was last cleared
    /// Single-object keys: [0] hashed over several bones, [1] root only (bones past the buffer).
    std::array<u64, 2> rt_bone_counts{};
    /// Whether the bound targets are the G-buffer's own (as RtBounce reads them).
    bool RtGBufferTargetsFit();
    std::vector<u32> rt_gbuffer_rejected; ///< pixel shaders of other 5-target draws (logged)
    /// Why a frame found no G-buffer albedo. Counts of this frame's 5-target draws with a
    /// depth: all, those in a second view, those reaching the RT block, those left out by their
    /// formats, those taken; plus the smallest and largest depth extent.
    std::array<u32, 5> rt_gb_diag{};
    std::array<u32, 4> rt_gb_diag_extent{};
    std::string rt_gb_diag_signature;
    u32 rt_gb_diag_logged = 0;
    std::string rt_frame_start_info; ///< the draw that started this frame (the display copy)
    u32 rt_draws_since_start = 0;
    void ReportRtSkips();
    /// Draws traced live or left out as unstable since the last report, by model.
    struct RtLiveDraw {
        u32 vs = 0, ps = 0, index_count = 0, vertices = 0, instances = 0;
        u32 record_bytes = 0, matrix_bytes = 0; ///< a batch shader's buffers (0: not a batch)
        u32 skin_bones = 0;          ///< bones the shader blends per vertex
        std::optional<u32> top_bone; ///< a batch's mesh: the highest bone its vertices use
        bool unstable = false;
        u64 draws = 0;
    };
    std::unordered_map<u64, RtLiveDraw> rt_live_draws;
    void ReportRtLiveTwins();
    void ReportRtMotionCover();
    /// BB_GPU_PROFILE: a timestamp where a render pass starts (vk_gpu_profiler.h).
    void MarkPass(const GraphicsPipeline* pipeline, const RenderState& state);
    bool SkipOutputlessDraw(const GraphicsPipeline* pipeline);
    void BindVertexBuffers(const GraphicsPipeline* pipeline,
                           const PreparedDraw* prepared = nullptr);
    void BindIndexBuffer(u32 index_offset = 0);
    /// bbport: BindVertexBuffers/BindIndexBuffer in two halves: obtaining the buffers
    /// (vertex_binds, index_bind) and recording the binds.
    void ResolveVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared);
    void EmitVertexBuffers();
    void ResolveIndexBuffer(u32 index_offset);
    void EmitIndexBuffer();

    void ResetBindings(bool is_compute);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    std::unique_ptr<DrawPreparation> draw_prep;
    std::unique_ptr<CameraMotion> camera_motion; // bbport: motion vectors (docs/upscaler.md)
    std::unique_ptr<SceneTargets> scene_targets;
    bool scene_started = false;
    std::unique_ptr<ObjectMotion> object_motion;
    bool motion_draw = false;
    u64 motion_geometry{};    ///< vertex-stream identity of the current direct draw
    bool gbuffer_draw = false;
    std::unique_ptr<RtGeometryCache> rt_cache; // bbport: RT geometry (docs/RT_SHADOWS.md)
    std::unique_ptr<RtAccel> rt_accel;         // BLAS per cache entry, TLAS
    std::unique_ptr<RtDebugView> rt_debug;     // debug view of the RT scene (null: RT off)
    VideoCore::ImageId last_colour_target{};   // the last draw's colour target 0 (RT debug view)
    std::unique_ptr<RtAlphaTextures> rt_alpha; // alpha of alpha-tested casters' textures
    std::unique_ptr<RtAlbedoTextures> rt_albedo_tex; // albedo textures of the cached scene
    std::unique_ptr<RtBounce> rt_bounce;       // path tracing (docs/RT_SHADOWS.md)
    bool rt_bounce_done = false;               ///< recorded this frame
    std::unique_ptr<RtFoliage> rt_foliage;     // opaque foliage votes, the mesh under the cursor
    std::unique_ptr<RtMeshMarks> rt_marks;     // mesh marks (foliage, ...)
    RtAreaSettings rt_areas;                   // per-area settings (rt_areas.txt)
    RtSunMarks rt_sun_marks;                   // per-area sun marks (path tracing's sun)
    RtSkyMarks rt_sky_marks;                   // per-area sky (colour, brightness, shape)
    RtAreaFog rt_area_fog;                     // per-area volumetric fog
    std::unique_ptr<RtAreaLights> rt_area_lights; // placed lights per area
    bool rt_foliage_done = false;              ///< added this frame
    bool rt_marks_done = false;                ///< marks recorded this frame
    std::unique_ptr<RtRrGuides> rt_rr_guides;  // DLSS Ray Reconstruction's guides (path tracing)
    bool rt_rr_logged = false;                 // the last `RT RR:` state printed
    bool rt_path_recorded = false;             // path tracing ran this frame
#ifndef BB_PT_PUBLIC
    bool rt_grade_recorded = false;            // exposure dispatch included a style
#endif
    bool rt_rr_guides_recorded = false;        // this frame's guides are recorded (RtRrGuides)
    const char* rt_rr_frame_problem = nullptr;  // status for this frame's denoiser selection
    void UpdateMarkedGlass();
    std::vector<u32> rt_marked_glass; ///< the entries marked Glass (RtAccel::SetMarkedGlass)
    /// See-through glass: per cache entry, 1 = its G-buffer draws are left out (as of cache
    /// generation `rt_hidden_generation`). `rt_hide_draw`: the current draw is one of them.
    std::vector<u8> rt_hidden_entries;
    u64 rt_hidden_generation = 0;
    /// Set by RtInstancePlacements: the root matrix's address when the draw is keyed by it
    /// (its palette reads as zeros because the GPU places it), else 0.
    u64 rt_gpu_root = 0;
    /// The root matrix address of a draw whose palette reads as zeros. Same as rt_gpu_root, but
    /// also set on the c77a0097 / adf9e624 path, which keeps rt_gpu_root 0 so that those roof
    /// pieces are not traced live. Most pieces of one character share it; the held copies'
    /// removed-piece rule uses it (RtGeometryCache::StillCameraMove).
    u64 rt_character_root = 0;
    bool rt_see_through = false;
    bool rt_hide_draw = false;
    /// Empty for ordinary draws. A packed draw can contain both hidden and visible placements.
    std::vector<u8> rt_hidden_instances;
    /// The final combine's target this frame: the HDR picture the upscaler reconstructs. The
    /// volumetric fog goes over it and the picture is captured from it at the upscale's trigger
    /// (OnSceneFinished), after the sky dome and the effects. Without the upscaler both happen
    /// at the game's scene copy draw.
    VideoCore::ImageId rt_fog_picture{};
    /// A particle draw's sprite texture for RtBounce::ParticleLightMode: the first sampled
    /// image of sprite size, fingerprinted by its contents. Fingerprints are kept per address
    /// and refreshed every few seconds.
    RtBounce::SpriteTexture SpriteTextureOf(const GraphicsPipeline* pipeline,
                                            const PreparedDraw* prepared, bool overlay = false);
    struct SpriteFingerprint {
        RtBounce::SpriteTexture texture;
        u32 format = 0;
        u32 frame = 0;
        u64 old_key = 0; ///< the older fingerprint (64 KB from the address), to migrate marks
    };
    std::unordered_map<VAddr, SpriteFingerprint> sprite_fingerprints;
    /// The current draw is skipped: a game light pass that path tracing replaces (ambient,
    /// tiled lamps), or a hidden sun shaft draw.
    bool rt_skip_light_draw = false;
    int rt_light_skip_logged = -1; ///< last logged state (1 skipped, 0 kept, -1 none)
    bool rt_sun_shaft_skip_logged = false;
    std::unordered_set<u64> rt_hidden_meshes; ///< RtGlassMesh of the hidden entries
    /// See-through counters (log): 0 G-buffer draws of a glass mesh, 1 their entry hidden,
    /// 2 left out, 3 drawn to capture, 4 instanced, 5 not cached, 6 other passes' draws left
    /// out, 7 other passes' draws kept (no scene depth).
    std::array<u32, 8> rt_glass_counts{};
    u64 rt_glass_next_log = 0;
    std::unordered_set<u64> rt_glass_logged; ///< other passes' pixel shaders logged
    VideoCore::ImageId rt_albedo_image{};      ///< this frame's G-buffer 2 (sRGB albedo)
    VideoCore::ImageId rt_diffuse_image{};     ///< this frame's diffuse light target
    VideoCore::ImageId rt_specular_image{};    ///< this frame's specular light target
    VideoCore::ImageId rt_scene_source{};      ///< the scene copy's image 0, until captured
    /// The last image 0 a scene-copy draw bound through the full BindTextures path. With a
    /// still camera the cached descriptor-set fast path skips that loop, so rt_scene_source
    /// stays empty although the copy draws every frame. The bindings are unchanged then, so
    /// this id is still the picture. Cleared with the area.
    VideoCore::ImageId rt_scene_source_last{};
    bool rt_scene_copy_seen = false;           ///< a scene-copy draw ran this frame
    bool rt_picture_captured = false;          ///< OnSceneFinished captured the picture
    VideoCore::ImageId rt_post_picture{};      ///< the scene copy's target (eye adaptation)
    VideoCore::ImageId rt_combine_target{};    ///< the final combine's target (lamp glow)
    VideoCore::ImageId rt_water_target{};      ///< the game's water draws' target (the surface)
    VideoCore::ImageId rt_water_layer_target{}; ///< the target of the layer's draws under it
    std::unique_ptr<RtBaked> rt_baked;         // the baked light: measured, hidden (debug)
    bool rt_baked_done = false;                ///< RtBaked recorded this frame
    VideoCore::ImageId rt_g4_image{};          ///< this frame's G-buffer 4 (baked diffuse)
    VideoCore::ImageId rt_g5_image{};          ///< this frame's G-buffer 5 (baked specular)
    std::array<VideoCore::ImageId, 6> rt_gbuffer_targets{}; ///< the last G-buffer draw's targets
    VideoCore::ImageId rt_sun_class_image{};   ///< the sun pass's image 0 (material class in .a)
    VideoCore::ImageId rt_camera_class_image{}; ///< current main sun pass's class image
    bool rt_sun_class_logged = false;
    /// What path tracing needs of the sun pass's table this frame.
    RtBaked::SunScan RtSunScan() const;
    /// The RT albedo and alpha test of the current draw's pixel shader, or null (RtCaptureDraw).
    const RtGeometryCache::DrawInfo::Surface* RtDrawSurface(
        const Shader::Info& fs, RtGeometryCache::DrawInfo::Surface& out);
    const RtGeometryCache::DrawInfo::Alpha* RtDrawAlpha(const Shader::Info& fs,
                                                        RtGeometryCache::DrawInfo::Alpha& out);
    VideoCore::ImageId rt_mask_image{};        ///< this frame's sun mask (RtBounce::SunMaskShader)
    bool rt_dynamic_built = false;           ///< this frame's dynamic BLAS is built (first trace)
    RtDynamicGeometry rt_dynamic_geometry{}; ///< this frame's (RtGeometryCache::RecordDynamic)
    VideoCore::ImageId rt_ao_image{};          ///< this frame's AO image (AoUpsampleShader)
    bool rt_ao_done = false;                   ///< path tracing cleared it this frame
    int rt_ao_path_logged = -1;                ///< path tracing's AO state last logged
    std::array<float, 3> rt_sun{};             ///< toward the sun: floats 80-82 of the G-buffer constants
    bool rt_sun_valid = false;                 ///< rt_sun is from this frame
    /// The G-buffer's depth size: the scene's (last frame's largest) and this frame's largest.
    std::array<u32, 2> gbuffer_main_extent{}, gbuffer_frame_extent{};
    /// Inside a smaller second view's passes (a reflection): left out of RT (Draw).
    bool rt_second_view = false;
    std::vector<std::array<u32, 2>> rt_second_view_logged;
    /// Path-traced water reflections (docs/RT_SHADOWS.md, "Path-traced water reflections: the
    /// sewer"). `rt_second_view_draw`: the current draw is one of the second view's G-buffer
    /// draws. `rt_mirror_views`: this frame's second views, each with its camera (floats
    /// 183/187/191 of its constants) and its finished picture (its final combine's target).
    /// Several views per frame are possible, each paired with its own picture: a view starts
    /// at its first G-buffer draw after the last one's picture.
    bool rt_second_view_draw = false;
    struct RtMirrorView {
        std::array<float, 3> eye{};
        bool eye_valid = false;
        VideoCore::ImageId picture{};
        u32 draws = 0;
    };
    std::vector<RtMirrorView> rt_mirror_views;
    std::string rt_mirror_signature; ///< the frame's views as last logged
    u32 rt_mirror_logged = 0;
    /// The shot log (cutscenes cut the camera): the camera of the last traced frame.
    std::array<float, 12> rt_shot_view{};
    float rt_shot_fov = 0.0f;
    bool rt_shot_valid = false;
    u64 rt_shot_frame = 0;
    u32 rt_shots_logged = 0;
    /// The game's water view skipped (RtTuning::WaterViewSkip): the second view's target size (its
    /// draws are those into targets of that size while rt_second_view), the draws skipped
    /// this frame, the state last logged.
    std::array<u32, 2> rt_second_view_extent{};
    u32 rt_second_view_skipped = 0;
    bool rt_second_view_skip_logged = false;
    bool SkipSecondView() const;
    void NoteMirrorCamera(const float* constants) {
        if (!rt_mirror_views.empty()) {
            rt_mirror_views.back().eye = {constants[183], constants[187], constants[191]};
            rt_mirror_views.back().eye_valid = true;
        }
    }
    bool rt_draw = false;            ///< current direct draw may be captured into rt_cache
    bool rt_forward_pane_draw = false;
    bool rt_constants_valid = false; ///< this draw's VS scene constants were read
    std::array<float, 216> rt_constants{};
    std::array<float, 216> rt_forward_pane_constants{};
    std::unique_ptr<TemporalUpscaler> upscaler; // bbport: FSR (docs/upscaler.md)
    std::array<float, 2> draw_jitter{};         ///< viewport offset of the current draw, pixels
    std::array<float, 2> target_scale{1.0f, 1.0f}; ///< pass drawn into the upscaler's output-size images
    struct UiPass {
        bool active = false;    ///< the current pass is redirected into the output-size images
        bool native_ui = false; ///< the upscaler's redirect draws the native UI
        std::pair<u32, u32> guest{1, 1};
        std::pair<u32, u32> output{1, 1};
    } ui_pass; ///< what UpdateUiTransform scales from
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    using RenderTargetInfo = std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc>;
    std::array<RenderTargetInfo, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc> db_desc;
    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;
    boost::container::static_vector<VideoCore::ImageId, Shader::NUM_IMAGES> bound_images;
    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        bool is_written;
    };
    boost::container::static_vector<BoundBuffer, Shader::NUM_BUFFERS> bound_buffers;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;

    // bbport: bindings point at their description instead of copying it (a hot spot): into
    // image_desc_cache for memoized lookups (pinned for the current BindTextures call), else
    // into image_desc_storage.
    using ImageBindingInfo = std::pair<VideoCore::ImageId, const VideoCore::TextureCache::ImageDesc*>;
    // bbport: texture descriptions depend only on the T# and three resource flags; building
    // them (mip layout sizes) for every binding of every draw was a hot spot.
    struct ImageDescCacheEntry {
        std::array<u64, 4> sharp{};
        u32 flags = ~0u;
        VideoCore::TextureCache::ImageDesc desc;
        // Memoized FindImage for bindings without mip overrides (TextureBindingMemo).
        u64 found_generation = ~0ULL;
        VideoCore::ImageId found_id{};
        VideoCore::TextureCache::ImageDesc found_desc;
        u64 pinned = 0; ///< bind_epoch of the BindTextures call referencing found_desc
        u64 last_use = 0;
        // Memoized FindView for found_id (after the depth redirect): valid while the entry's
        // FindImage memo holds and the image keeps this backing (TextureViewMemo).
        VideoCore::TextureCache::ViewMemo view_memo;
    };
    std::array<ImageDescCacheEntry, 4096> image_desc_cache{};
    u64 desc_use_counter = 0;
    /// Entries replacing pinned cache slots during one BindTextures call.
    boost::container::static_vector<ImageDescCacheEntry, Shader::NUM_IMAGES> image_desc_overflow;
    boost::container::static_vector<VideoCore::TextureCache::ImageDesc, Shader::NUM_IMAGES * 2>
        image_desc_storage;
    u64 bind_epoch = 0;
    // bbport: render/depth target lookups memoized by their raw register bytes while image
    // registrations are unchanged (the descriptions depend only on those registers).
    struct TargetMemo {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u64 generation = ~0ULL;
        VideoCore::ImageId image_id{};
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::array<TargetMemo, 64> target_memo{};
    // bbport: consecutive draws mostly keep their targets; the slot's description (cb_descs,
    // db_desc) is then still the right one and is neither looked up nor copied.
    struct LastTarget {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u64 generation = ~0ULL;
        VideoCore::ImageId image_id{};
    };
    std::array<LastTarget, AmdGpu::NUM_COLOR_BUFFERS + 1> last_targets{}; ///< CBs, then DB
    template <typename... Parts>
    VideoCore::ImageId FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                          LastTarget& last, auto&& make_desc,
                                          const Parts&... parts);
    /// The prepared draw whose pipeline the current Draw uses (its sharps are valid), or null.
    const PreparedDraw* bind_prepared = nullptr;
    /// `hash` is ImageDescHash(sharp, res), computed by a draw-preparation worker or here.
    ImageDescCacheEntry& CachedImageDescEntry(const AmdGpu::Image& sharp,
                                              const Shader::ImageResource& res, u64 hash);
    ImageDescCacheEntry& CachedImageDescEntry(const AmdGpu::Image& sharp,
                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res, ImageDescHash(sharp, res));
    }
    const VideoCore::TextureCache::ImageDesc& CachedImageDesc(const AmdGpu::Image& sharp,
                                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res).desc;
    }
    boost::container::static_vector<ImageBindingInfo, Shader::NUM_IMAGES> image_bindings;
    struct VertexBinds {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::Buffer> host_buffers;
        VertexInputs<vk::DeviceSize> host_offsets;
        VertexInputs<vk::DeviceSize> host_sizes;
        VertexInputs<vk::DeviceSize> host_strides;
        u32 num_buffers = 0;
    } vertex_binds;
    struct IndexBind {
        vk::Buffer handle;
        u64 offset;
        u32 size;
        vk::IndexType type;
    } index_bind{};
    /// The direct draw whose vertex/index buffers BindResources may resolve early.
    struct DrawInputs {
        const GraphicsPipeline* pipeline;
        const PreparedDraw* prepared;
        u32 index_offset;
        bool is_indexed;
        bool pending;
        bool resolved;
    } draw_inputs{};
    // bbport: textures of a draw bound on the helper thread while this thread binds buffers.
    static bool BindHelperWanted();
    BindHelper bind_helper{BindHelperWanted()};
    struct TextureTask {
        struct Stage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<Stage, Shader::MaxStageTypes> stages;
        u32 count = 0;
        u32 completed = 0; ///< stages the helper bound; the rest are bound after the join
        bool barrier = false;
    } texture_task;
    /// Draws whose textures the helper bound completely, partly or not at all (BB_FRAME_STATS).
    u64 helper_full = 0, helper_partial = 0, helper_serial = 0;
    /// The memoized cache entry of each image binding (FindImage memo taken), else null.
    boost::container::static_vector<ImageDescCacheEntry*, Shader::NUM_IMAGES> image_binding_entries;
    bool fault_process_pending{};
    bool attachment_feedback_loop{};
    bool needs_barrier{};
    // bbport: two-stage draw pipeline (stage B state; the thread is the last member so it
    // stops first).
    static inline thread_local const AmdGpu::Regs* stage_regs = nullptr;
    static inline thread_local const AmdGpu::ComputeProgram* stage_cs = nullptr;
    static inline thread_local s32 stage_queue = 0;
    AmdGpu::Regs pipe_regs{};
    bool pipe_synced = false;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> pipe_cb_extent{};
    AmdGpu::CbDbExtent pipe_db_extent{};
    /// Stage A: small read-only guest buffers copied into the constant ring for a packet.
    struct RingBinding {
        u32 index;  ///< buffer resource of the stage
        u32 size;
        u64 offset; ///< in the ring
        VAddr address;
    };
    struct PendingWrite {
        VAddr begin;
        VAddr end;
        u64 position;
    };
    std::vector<PendingWrite> pending_writes;
    VAddr pending_min = ~VAddr{0}, pending_max = 0; ///< bounds of pending_writes
    u32 pending_checks = 0;
    u64 proxy_samples = 0; ///< texture bindings that read a scene proxy (statistics)
    float sampler_lod_bias = 0.0f; ///< bbport: extra bias of this draw's samplers
    bool scene_debug_frame = false; ///< BB_SCENE_DEBUG: this frame's passes are printed
    bool PendingWriteOverlaps(VAddr address, u64 size);
    /// Stage B: the ring bindings of the stages of the packet being recorded.
    struct RingStage {
        const Shader::Info* info;
        const RingBinding* bindings;
        u32 count;
    };
    std::array<RingStage, Shader::MaxStageTypes> ring_stages{};
    u32 num_ring_stages = 0;
    const RingBinding* FindRingBinding(const Shader::Info& stage, u32 index) const {
        for (u32 i = 0; i < num_ring_stages; ++i) {
            if (ring_stages[i].info == &stage) {
                for (u32 j = 0; j < ring_stages[i].count; ++j) {
                    if (ring_stages[i].bindings[j].index == index) {
                        return &ring_stages[i].bindings[j];
                    }
                }
                return nullptr;
            }
        }
        return nullptr;
    }
    std::unique_ptr<ConstantRing> constant_ring;
    /// bbport: the check of indirect dispatches' group counts (vk_indirect_guard.h).
    std::unique_ptr<IndirectGuard::Checker> indirect_guard;
    /// Submissions (prepared draws) kept alive until stage B reaches the position.
    std::deque<std::pair<u64, std::shared_ptr<const void>>> pipe_keepalive;
    std::unique_ptr<DrawPipe> draw_pipe;
    u32 draws_since_submit = 0;
    std::chrono::steady_clock::time_point last_submit{};
};

} // namespace Vulkan
