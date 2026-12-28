// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: persistent world-space geometry cache for ray tracing.
//
// Static G-buffer draws are captured once per placement: the RtCapture vertex shader variant
// stores their clip positions, and at the next frame start rt_geometry.comp converts them to
// world positions in an RT-owned arena (usable as acceleration structure build input). Indices
// are rebased on the CPU into a second arena. Entries live until they are evicted or the area
// changes; animated meshes are captured again every frame (RecordDynamic).
// Consumers (RtAccel) only read Entries() and the arena addresses.
// Design: docs/RT_SHADOWS.md, "Sub-milestone M1a".

#pragma once

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_cache_policy.h"
#include "video_core/renderer_vulkan/rt_movable_objects.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;
class RtMeshMarks;

/// Maximum animated alpha-tested draws (hair, capes, swaying lanterns and foliage) a frame,
/// one alpha part each (RtGeometryCache::DynamicAlphaDraws; RtDynamicGeometry carries them to
/// RtAccel).
inline constexpr u32 DynamicAlphaPartsPerFrame = 64;

/// This frame's animated meshes (player, NPCs) as one geometry: world positions and u32 indices
/// into them (RtGeometryCache::RecordDynamic, RtAccel::BuildDynamic). Empty: none drawn.
struct RtDynamicGeometry {
    u64 vertices = 0;
    u64 indices = 0;
    u32 vertex_count = 0;
    u32 index_count = 0;
    /// The same animated meshes in the same order as the last recorded frame (a hash of every
    /// value of `indices`, with the counts), and fewer than
    /// RtGeometryCache::DynamicUpdatesAtMost updates in a row: the BLAS may be updated in place
    /// instead of built. The positions are then written as for a refit: a non-finite vertex
    /// keeps last frame's position and one inactive since the build stays inactive, since an
    /// update must not turn triangles on or off.
    bool update = false;
    /// Alpha-tested parts (hair, capes): one BLAS geometry per draw; the alpha table row of
    /// geometry g is 1 + alpha_custom_index + g (the TLAS instance's custom index).
    struct Part {
        u64 vertices = 0;
        u64 indices = 0;
        u32 vertex_count = 0;
        u32 index_count = 0;
    };
    std::array<Part, DynamicAlphaPartsPerFrame> alpha_parts{};
    u32 alpha_count = 0;
    u32 alpha_custom_index = 0;
    /// Textures at ray hits (RtGeometryCache::SurfaceTable): this frame's rows of the textured
    /// draws, two each from `surface_row` on: (first triangle, triangles, layer, blended
    /// layer + 1 or 0), (tint rgb, blended layer weight); triangles in `indices`.
    u32 surface_row = 0;
    u32 surface_rows = 0;
    /// Held dynamics: animated meshes the game culled this frame, frozen at their last pose,
    /// as one geometry in the held arena (own BLAS, RtAccel::HeldCustomIndex). Empty: none.
    u64 held_vertices = 0; ///< held vertex arena address
    u64 held_indices = 0;  ///< this frame's index list (a FrameSlots ring slot)
    u32 held_index_count = 0;
};

class RtGeometryCache {
public:
    RtGeometryCache(const Instance& instance, Scheduler& scheduler);
    ~RtGeometryCache();

    /// Capture buffers exist and the RtCapture shader variants are compiled.
    [[nodiscard]] bool Enabled() const noexcept { return enabled; }
    /// This frame captures (setting on, kill switch off). Fixed per frame.
    [[nodiscard]] bool Active() const noexcept { return active; }

    /// Start of a frame (display pass): converts last frame's captures, follows area changes.
    void OnFrameStart();
#ifndef BB_PT_PUBLIC
    void StaggerIndexChecks(bool enabled) { index_ranges.SetStaggered(enabled); }
#endif

    struct DrawInfo {
        Rt::DrawKey key;
        const float* constants{}; ///< the draw's 864-byte scene constants (216 floats)
        const void* indices{};    ///< guest index data (indexed draws only)
        u32 index_size{};
        bool restart{};
        bool alpha_tested{};          ///< the pixel shader discards (leaf cards, grass)
        u32 largest_buffer{};         ///< diagnostics: largest VS buffer except the 864 bytes
        u64 pixel_shader{};           ///< diagnostics
        u32 cull{};                   ///< diagnostics: cull back | cull front << 1 | front face << 2
        std::array<float, 4> viewport{}; ///< diagnostics: x scale, y scale, x offset, y offset
        std::array<float, 4> viewport_depth{}; ///< diagnostics: z scale, z offset, z min, z max
        u32 depth{};   ///< diagnostics: DB_DEPTH_CONTROL as is (AmdGpu::DepthControl)
        u32 stencil{}; ///< diagnostics: front test value | mask << 8 | write mask << 16 | op << 24
        std::array<float, 2> poly_offset{}; ///< diagnostics: front scale, offset (enabled only)
        u32 depth_image = ~0u; ///< diagnostics: the depth target's texture cache image
        Motion::VertexRange vertices; ///< referenced range, including the base vertex
        /// Instanced draws whose instances are separate placements (a per-frame packed list):
        /// one placement hash per instance, one entry each. Empty: the key's placement.
        std::span<const u64> instance_placements;
        /// Keyed by the root matrix's address (Rt::Entry::gpu_root), else 0.
        u64 gpu_root{};
        /// The root matrix address where the palette reads as zeros (most, not all, of one
        /// character's pieces share it; also set where gpu_root is kept 0), else 0.
        u64 character_root{};
        /// Bones the vertex shader blends per vertex (Info::rt_skin_bones; 2+: skinned).
        u32 skin_bones{};
        /// Alpha-tested draws whose pixel shader alpha test is reproduced (Info::rt_alpha):
        /// what the capture stores and how rt_geometry.comp turns it into alpha vertices.
        struct Alpha {
            u32 outputs;    ///< vertex outputs: coordinates | factor << 8 (RtCapture)
            u32 select;     ///< rt_geometry.comp alpha_select, without bit 31
            std::array<float, 4> uv_transform; ///< u scale, u offset, v scale, v offset
            float threshold;
            u32 layer;      ///< RtAlphaTextures layer
        };
        const Alpha* alpha{};
        /// Opaque draws whose pixel shader albedo is reproduced (Info::rt_albedo): the capture
        /// stores the texture coordinates' output and rt_geometry.comp turns it into surface
        /// vertices; the surface table row holds the texture layer and the tint
        /// (docs/RT_SHADOWS.md, "Textures at ray hits").
        struct Surface {
            u32 outputs;    ///< vertex outputs: coordinates (RtCapture)
            u32 select;     ///< rt_geometry.comp alpha_select, without bits 30-31
            std::array<float, 4> uv_transform; ///< u scale, u offset, v scale, v offset
            std::array<float, 3> tint;
            u32 layer;      ///< RtAlbedoTextures layer
            float overlay;  ///< weight of the blended layer (Info::rt_albedo.overlay)
            /// The layer's texture (RtAlbedoTextures layer, ~0u: none or left out) and its
            /// coordinates' components of the same output (rt_geometry.comp bits 8-11).
            u32 overlay_layer = ~0u;
            u32 overlay_select = 0;
            /// The albedo as a program (Info::rt_program; animated draws only): ops as
            /// rt_bounce.comp RunProgram reads them (code | a << 8 | b << 16 | c << 24,
            /// constant), count | r << 8 | g << 16 | b << 24, the samples' layers (8 bits
            /// each). `outputs` and `extra_outputs` then hold the inputs' vertex outputs,
            /// captured raw.
            bool program = false;
            u32 program_info = 0;
            u32 program_layers = 0;
            u32 extra_outputs = 0xffffu; ///< vertex outputs c | d << 8 (RtCapture)
            std::array<u32, 2 * 128> program_words;
        };
        const Surface* surface{};
        const RtMeshMarks* marks{}; ///< borrowed only for this call to PrepareDraw
    };
    /// RT parameter index for the draw's push constants (0: nothing to capture). `outcome`
    /// says why (diagnostics).
    u32 PrepareDraw(const DrawInfo& draw, Rt::Skip& outcome);

    template <class Scan>
    Motion::IndexRangeCache::Result IndexRange(const Motion::IndexRangeCache::Key& key,
                                               Scan&& scan) {
        return index_ranges.Get(key, frame, scan);
    }

    [[nodiscard]] std::span<const Rt::Entry> Entries() const { return policy.Entries(); }
    /// The cached entry of a draw's key, if any.
    [[nodiscard]] std::optional<u32> Lookup(const Rt::DrawKey& key) const {
        return policy.Peek(key);
    }
    /// Boxes (min, max) of GPU-placed entries a re-capture found moved since the last call:
    /// see-through glass inside them moved with them (its draws are left out, never
    /// re-captured), so the rasterizer has it recaptured (Recapture).
    [[nodiscard]] std::vector<std::array<float, 6>> TakeMovedBoxes() {
        return std::exchange(moved_boxes, {});
    }
    /// Evicts a static entry for a fresh capture (see-through glass of a moved door).
    void Recapture(u32 entry);
    /// A draw of `entry` left out (see-through glass): still drawn by the game, so it counts as
    /// seen (else UpdateSuperseded would take the panes for a replaced LOD); no more
    /// re-captures (a re-capture would never be drawn).
    void LeftOutDraw(u32 entry) {
        if (entry < policy.Entries().size()) {
            policy.Entries()[entry].next_check = 0;
            policy.Seen(entry, frame);
        }
    }
    [[nodiscard]] u64 VertexAddress() const noexcept { return world_address; }
    /// The buffer behind VertexAddress (the world ring, then the alpha entries' positions):
    /// RtAccel copies opaque entries' positions out of the ring for its merged BLAS.
    [[nodiscard]] vk::Buffer WorldBuffer() const noexcept {
        return world ? world->buffer : vk::Buffer{};
    }
    [[nodiscard]] u64 IndexAddress() const noexcept { return index_address; }
    /// Changes whenever entries are dropped (area change): consumers rebuild everything.
    [[nodiscard]] u64 Generation() const noexcept { return generation; }
    /// The area (AA*100+BB; 0 before the first): the map the camera stands in (RtStandingMap);
    /// until that is known, the first map of this load, kept while neighbours join
    /// (runtime_current_map goes 0 then). The sun, sky, fog and light marks key on it.
    [[nodiscard]] u32 Map() const noexcept { return map; }
    /// The area's time of day: the light set the game opened for that map (Central Yharnam: 0
    /// in the evening, 2 at night; the numbers are each map's own). -1: not known.
    [[nodiscard]] int MapTime() const noexcept { return map_time; }
    /// Changes whenever entries are marked dynamic: consumers rebuild what they trace.
    [[nodiscard]] u64 DynamicVersion() const noexcept { return policy.DynamicVersion(); }
    [[nodiscard]] u64 Frame() const noexcept { return frame; }
    /// The path trace reads the G-buffer now (diagnostics: which of the frame's draws it saw).
    void NoteTrace(u32 depth_image) noexcept {
        trace_depth_image = depth_image;
        trace_draw_number = frame_draw_number;
        if (probe_draw_number) {
            trace_after_probe = true;
        }
        ++traces;
    }
    /// One line on an entry for the probes' logs: shaders, size, box, its key, when drawn.
    [[nodiscard]] std::string Describe(u32 entry) const;
    /// The probe's TLAS truth (RtAccel::Status), appended to Describe when set.
    std::function<std::string(u32)> accel_status;
    /// The Foliage / Not foliage mesh mark on a model (RtMeshMarks::LeafVerdict; +1 foliage,
    /// -1 not foliage, 0 unmarked), asked for each live alpha part: otherwise an animated part
    /// (a lantern's cage) is judged by its vertex shader family alone, whatever its static
    /// copy's marks say.
    std::function<int(u64 shader, u64 pixel_shader, u32 triangles, u32 vertices)> leaf_verdict;
    /// The entries whose box nearly touches a world point (the path probe's pixel), with their
    /// status flags: which mesh the pixel shows and why it may be missing from the TLAS.
    [[nodiscard]] std::string DescribeAt(const std::array<float, 3>& point) const;
    /// The probe's ray walk: the cached boxes a ray from `origin` along `dir` crosses.
    [[nodiscard]] std::string DescribeRay(const std::array<float, 3>& origin,
                                          const std::array<float, 3>& dir) const;

    /// World positions of opaque entries are only read by their BLAS build: they live in a ring
    /// (WorldRingVertices) whose space is reused once the build reading an item is done on the
    /// GPU. RtAccel reports each entry's recorded build (NoteBuildRecorded) or that none will
    /// come (NoteNeverBuilt), by entry and serial: slots are reused, so entry indices do not
    /// follow build order. Alpha entries (refits, alpha test) and moving objects' parts keep
    /// theirs, after the ring, at WorldRingVertices + alpha_vertex_offset.
    void ReleaseWorld();
    /// Entry `entry`'s (of `serial`) BLAS build was recorded at scheduler tick `tick`.
    void NoteBuildRecorded(u32 entry, u32 serial, u64 tick);
    /// Entry `entry` (of `serial`) will never get a BLAS build (skipped for good).
    void NoteNeverBuilt(u32 entry, u32 serial);
    /// RtFoliage: entries the camera's rays met in front of the surface the game drew, at
    /// enough sampled pixels since cache frame `since` (CachePolicy::NotInPicture).
    void NoteNotInPicture(const std::vector<u32>& met, u64 since);
    /// The shot log (Rasterizer, a camera cut): what the cache did since the last call.
    [[nodiscard]] std::string TakeShotReport();
    /// BB_RT_DRAW_PROBES=1: per-draw and per-entry diagnostic log bursts (the animated draws
    /// of one frame in 600, the draw survey, the character-like entry lists). Off by default:
    /// stdout is unbuffered, and hundreds of lines in one frame stall it for over 100 ms.
    static bool DrawProbes();
    /// The leaf shape rule (docs/RT_SHADOWS.md, "Leaf shape"): an alpha-tested sheet (most of
    /// its area on BigTriangle triangles: a far building's cut-out) is no leaf unless marked
    /// foliage. BB_RT_LEAF_SHAPE=0: off (still measured and logged).
    static bool LeafShapeRule();
    /// m^2: no leaf card is this big (rt_geometry.comp BigTriangle).
    static constexpr float BigTriangle = 1.0f;
    /// A sheet: at least this share of its area on BigTriangle triangles.
    static constexpr float SheetShare = 0.5f;
    static constexpr u32 WorldRingVertices = 1u << 21;
    static constexpr u32 AlphaVertices = 6u << 20;

    /// RT alpha test table for shadow rays: a header (index arena address, alpha vertex arena
    /// address) then per entry u32x4 (alpha vertex offset, index offset, layer, threshold).
    /// Null when the alpha test is off.
    [[nodiscard]] vk::Buffer AlphaTable() const noexcept {
        return alpha_table ? alpha_table->buffer : vk::Buffer{};
    }
    /// Textures at ray hits (rt_bounce.comp SurfaceAlbedo): a header row (index arena address,
    /// surface vertex arena address), then per entry two u32x4 rows: (surface vertex offset + 1,
    /// 0: none; index offset; texture layer; flags), (tint rgb as floats; 0). The surface
    /// vertices are the entry's texture coordinates (float2). Flag SurfaceAlphaCoords: the
    /// offset is in the alpha vertices (alpha-tested meshes, coloured at the alpha test's
    /// coordinates). After the static rows: FrameSlots x DynamicSurfaceDraws animated draws'
    /// rows, then FrameSlots x DynamicAlphaDraws animated alpha parts' (by alpha custom index),
    /// then the albedo programs' rows. Null when off.
    [[nodiscard]] vk::Buffer SurfaceTable() const noexcept {
        return surface_table ? surface_table->buffer : vk::Buffer{};
    }

    /// Animated meshes are captured every frame they are drawn (not cached): at most this many
    /// vertices and indices a frame, all draws together. A draw over the budget is traced
    /// from its held copy instead (PrepareDynamic).
    static constexpr u32 DynamicVertices = 1u << 19, DynamicIndices = 3u << 19;
    /// Animated alpha-tested draws (hair, capes, swaying lanterns and foliage), one alpha part
    /// each: at most this many parts, vertices and indices a frame, and triangles a part. When
    /// they do not all fit, the nearest are admitted first (LiveAlphaRecord).
    static constexpr u32 DynamicAlphaDraws = DynamicAlphaPartsPerFrame,
                         DynamicAlphaVertices = 1u << 18, DynamicAlphaIndices = 3u << 18,
                         DynamicAlphaTriangles = 1u << 17;
    static_assert(std::tuple_size_v<decltype(RtDynamicGeometry::alpha_parts)> ==
                  DynamicAlphaDraws);
    /// Animated opaque draws with textures at ray hits: at most this many a frame (surface
    /// table rows per frame slot). Their coordinates follow the static ones, from
    /// SurfaceVertices on, DynamicPairs pairs per vertex.
    static constexpr u32 DynamicSurfaceDraws = 64;
    /// Held dynamics (docs/RT_SHADOWS.md, "Held dynamics built"): animated meshes are only in
    /// the TLAS on frames the game draws them, and the game frustum-culls them, so an
    /// off-screen animated caster would lose its shadow. Each animated mesh's last converted
    /// pose is kept in a held arena and appended to the frame when the game culls the mesh,
    /// until it is not drawn for HoldFrames or the arena needs the room (oldest first).
    /// BB_RT_NO_HELD=1: off. The arena holds a room's whole animated population, not just
    /// one view's, so turning the camera does not evict the copies it exists for.
    static constexpr u32 HeldVertices = 1u << 19, HeldIndices = 3u << 19;
    /// Frames a copy is kept without its mesh being drawn (BB_RT_HOLD_FRAMES overrides). An
    /// occluder can stay culled for as long as the player stands somewhere, so a short hold
    /// only delays the leak.
    static u64 HoldFrames();
    /// A copy drawn this recently is never evicted for a new allocation: a just-culled copy is
    /// the shadow caster the arena exists for, and per-frame churn (instanced effects resizing
    /// every frame) would evict them within a few frames of the camera turning. The new draw
    /// goes unheld instead and tries again next frame.
    static constexpr u64 HeldKeepFrames = 30;
    /// An animated draw left out (over the budget, `why`): counted, and the first few of each
    /// 600 frames logged.
    void NoteCapped(const DrawInfo& draw, const char* why);
    u64 capped_window = ~0ull;
    u32 capped_logged = 0;
    /// Albedo programs (DrawInfo::Surface::program): at most ProgramOps ops, two a surface table
    /// row; each animated draw and alpha part of a frame slot has its program rows after all
    /// the draws' rows.
    static constexpr u32 ProgramOps = 128, ProgramRows = ProgramOps / 2;
    /// Texture coordinate pairs per animated vertex: the texture's and the blended layer's, or
    /// a program's inputs raw (four outputs x two pairs).
    static constexpr u32 DynamicPairs = 8;
    /// After the G-buffer pass, once a frame: records the world conversion of this frame's
    /// animated draws and of the swaying entries' new positions (Refits). The result stays
    /// valid until the next frame's call.
    RtDynamicGeometry RecordDynamic();
    /// Whether the current dynamic BLAS replaces this cached tree at its location.
    [[nodiscard]] bool HasLiveTreeSamples() const;
    [[nodiscard]] bool LiveTreeReplaces(const Rt::Entry& e) const;
    /// Foliage sways in its vertex shader (wind): alpha entries within RefitRadius of the camera
    /// are captured again every frame they are drawn, written over their world positions by
    /// RecordDynamic, and their BLAS refitted (RtAccel::BuildDynamic). Entry indices.
    [[nodiscard]] std::span<const u32> Refits() const noexcept { return refits_ready; }
    /// The refits' held-vertex counters since the start (rt_geometry.comp RefitHeld): kept from
    /// the last frame (not finite), inactive since the build. For the device-fault report.
    [[nodiscard]] std::array<u32, 2> RefitHeldNow() const {
        if (!refit_held) {
            return {};
        }
        return {refit_held_mapped()[0], refit_held_mapped()[1]};
    }
    static constexpr float RefitRadius = 40.0f;
    static constexpr u32 RefitTrianglesPerFrame = 1000000; ///< refits cost ~0.16 ms per 400 k

private:
    static constexpr u32 NoRecheck = ~0u;
    struct Capture {
        u32 entry;
        u32 store_base;
        std::array<float, 12> clip_to_world; ///< affine rows, see rt_geometry.comp
        bool use_w;
        u32 recheck; ///< re-check slot (bounds only), or NoRecheck for a new entry
        u32 attr_base = NoAttributes; ///< alpha and surface entries: captured output pairs
        u32 alpha_select = 0;         ///< bit 30: surface vertices (else alpha vertices)
        std::array<float, 4> uv_transform{};
        u64 surface_offset = 0;       ///< surface entries: first surface vertex
        bool depth_check = false;     ///< probe re-check: uv_transform holds the z row
    };
    static constexpr u32 NoAttributes = ~0u;
    void RecordConversion();
    bool UpdateCamera(const float* constants);
    /// `outputs`: captured outputs a | b << 8, `extra_outputs` c | d << 8 (RtCapture).
    u32 WriteParam(u32 store_base, const DrawInfo& draw, u32 attr_base = 0, u32 outputs = 0,
                   u32 extra_outputs = 0xffffu);
    u32 PrepareDynamic(const DrawInfo& draw, Rt::Skip& outcome);
    u32 PrepareDynamicAlpha(const DrawInfo& draw, Rt::Skip& outcome);
    void ReadBounds();
    /// An alpha entry's shape from its bounds row (rt_geometry.comp Shape) into Entry::shape.
    void ReadShape(u32 entry, const u32* row);
    /// "RT leaf shape:" lines, a few a frame: an area's first frames bound hundreds of entries
    /// at once, and unbuffered stdout stalls on such bursts.
    std::deque<std::string> shape_lines;
    static constexpr u32 ShapeLinesPerFrame = 8, MaxShapeLogged = 4000;
    u32 shape_logged = 0;
    u64 shape_sheets = 0, shape_others = 0; ///< report: alpha entries measured
    void UpdateAlternatives();
    u64 alternatives_hidden = 0, alternatives_shown = 0, alternatives_logged = 0; ///< report
    void UpdateGone();
    static constexpr float GoneDistance = 40.0f; ///< m; farther props may be culled by distance
    static constexpr u64 MaxGoneLogged = 200;
    u64 gone_count = 0, gone_back = 0, gone_logged = 0; ///< report
    void UpdateSuperseded();
    u64 superseded_count = 0, superseded_back = 0, superseded_logged = 0; ///< report
    /// TakeShotReport's counters at the last call.
    Rt::CachePolicy::Stats shot_stats{};
    std::array<u64, 6> shot_counts{};
    u64 shot_frame = 0;
    u32 shot_entries = 0;
    /// G-buffer draws by pixel shader since the start: all, animated (UpdateGone).
    std::unordered_map<u64, std::array<u64, 2>> ps_draws;
    /// The frame each model (index count, vertex count) was last drawn by a G-buffer draw,
    /// whatever its key: a cached entry is not `gone` while its model is still drawn (a lantern
    /// the game draws by turns as a cached piece and in a live-traced batch).
    std::unordered_map<u64, u64> model_drawn;
    static u64 ModelKey(u32 index_count, u32 vertex_count) {
        return (u64(index_count) << 32) | vertex_count;
    }
    static constexpr u64 MaxTwinsLogged = 50;
    u64 twins_logged = 0;
    std::optional<u64> RingAllocate(u64 count, bool commit, u32 entry = 0);
    u32 AcquireRecheckSlot();
    void Drop(const char* reason);
    void Report();
    // Eviction (docs/RT_SHADOWS.md, "Yharnam opened; eviction built"): under arena pressure,
    // entries not drawn for a while leave the cache. Their arena ranges cool until the GPU is
    // done with every frame that could still read them (freed ranges are written over by new
    // captures).
    void EvictStale();
    /// Entry `i` leaves the cache now; its ranges cool from scheduler tick `tick` on.
    void EvictEntry(u32 i, u64 tick);
    void ReleaseCooled();
    static constexpr u64 EvictAge = 900, EvictAgeDynamic = 600, EvictMinAge = 120;
    static constexpr u64 EvictInterval = 30; ///< frames between passes (a full sort each)
    static constexpr double EvictHigh = 0.75, EvictLow = 0.65, EvictNearFill = 0.9;
    static constexpr float EvictKeepRadius = 100.0f; ///< m from the camera to the entry's box
    struct Cooling {
        u32 entry;  ///< the slot, given back for reuse once cooled (CachePolicy::ReturnSlot)
        u32 serial; ///< the evicted entry's (pendings of a later serial are not ours)
        u64 index_offset;
        u32 indices;
        u64 alpha_offset;
        u32 alpha_count;
        u64 surface_offset;
        u32 surface_count;
        u64 tick;
    };
    std::deque<Cooling> cooling;
    /// Surface rows released without evicting their entry (surface arena pressure).
    struct SurfaceCooling {
        u64 offset;
        u32 count;
        u64 tick;
    };
    std::deque<SurfaceCooling> surface_cooling;
    u64 surface_trimmed = 0; ///< report: entries whose texcoords were released
    u64 evicted_bytes = 0; ///< report: arena bytes freed by eviction so far
    u64 evicted_near = 0;  ///< report: evictions within EvictKeepRadius (arenas nearly full)
    u32 evict_kept_near = 0; ///< report: stale entries the last pass kept for their distance

    const Instance& instance;
    Scheduler& scheduler;
    bool enabled = false;
    bool active = false;

    // Parameter ring (host visible): FrameSlots frames of ParamsPerFrame entries (two u32x4);
    // element 0 stays zero.
    static constexpr u32 FrameSlots = 4;
    /// Captures a frame: static ones stop at StaticParamsPerFrame (the conversion work a frame),
    /// animated draws have the rest. Animated draws check the limit too: past it a draw would
    /// write the next slot's entries and capture its vertices to the wrong place
    /// (docs/RT_SHADOWS.md, "Look-back slowdowns: the capture ring's overflow").
    static constexpr u32 ParamsPerFrame = 1024;
    static constexpr u32 StaticParamsPerFrame = 256;
    /// Frames a new key must be drawn in a row before it is captured (Rt::CachePolicy::Stable).
    static constexpr u32 StableFrames = 8;
    /// Per-instance placements instead pass once their key repeats within this many frames
    /// (Rt::CachePolicy::SeenAgain): a static matrix's hash repeats, an animated one never
    /// does, and the game repacks batch membership per frame, which starves an 8-frame
    /// streak.
    static constexpr u32 StableWindow = 30;
    static_assert(1 + FrameSlots * ParamsPerFrame <= 0xffff, "RT index is 16 bits of motion_param");
    std::array<u64, FrameSlots> params_ticks{};
    u32* params_mapped{};
    u32 params_used = 0;
    /// Report window: the most captures in a frame, frames over StaticParamsPerFrame,
    /// animated draws left out with the ring full.
    u32 params_peak = 0;
    u64 params_frames_over = 0, params_refused = 0;

    std::unique_ptr<RtBuffer> params, clip, world, index, bounds;
    /// Device-local twins of `bounds` and `recheck` that rt_geometry.comp's atomics hit: on the
    /// host buffers the atomics cross PCIe and serialize per entry, several milliseconds a
    /// frame. RecordConversion copies the frame's rows in and back out.
    std::unique_ptr<RtBuffer> bounds_gpu, recheck_gpu;
    // World ring (ReleaseWorld): opaque entries in capture order.
    struct RingItem {
        u32 entry;
        u32 serial;
        u64 offset, count;    ///< vertices
        u64 release_tick = 0; ///< 0: the build (or eviction) that frees it is not recorded yet
    };
    std::deque<RingItem> ring;
    u64 ring_head = 0;
    u64 ring_waits = 0; ///< report: captures put off because the ring was full
    u64 clip_address = 0, world_address = 0, index_address = 0, bounds_address = 0;
    u32* index_mapped{};
    u32* bounds_mapped{}; ///< world AABB per entry (rt_geometry.comp), read back when done
    struct BoundsPending {
        u32 entry;
        u32 serial; ///< a reused slot's entry is someone else: the result is dropped
        u64 tick;
    };
    std::vector<BoundsPending> bounds_pending;

    // Re-captures (ReadBounds): bounds of a cached entry recomputed from a fresh capture,
    // RecheckDelays[n] frames after the n-th check, compared within RecheckTolerance m plus
    // RecheckRelative of the entry's size. The slots and the per-frame rate must keep up with
    // panning, or character-like entries pile up on probation (not traced).
    static constexpr u32 RecheckSlots = 128;
    static constexpr u32 RechecksPerFrame = 16;
    static constexpr std::array<u64, 3> RecheckDelays{300, 1500, 3600};
    // Entries that may be characters (one instance, a skeleton-size VS buffer, 640 B-16 KiB):
    // their key does not always follow the pose (some character shaders hash a buffer of
    // zeros), so a character that held still for StableFrames is cached frozen and only a
    // re-capture sees it move. Checked often at first: a frozen copy inside the live mesh
    // darkens it. Map pieces with such buffers only pay a few more re-captures.
    static constexpr std::array<u64, 9> FastRecheckDelays{15, 30, 60, 120, 240, 480, 960, 1920,
                                                          3600};
    static bool MaybeAnimated(const Rt::Entry& entry) {
        return entry.key.instances == 1 && entry.largest_buffer >= 640 &&
               entry.largest_buffer <= 16384;
    }
    static u64 RecheckDelay(const Rt::Entry& entry, u32 checks) {
        const auto& delays = MaybeAnimated(entry) ? std::span<const u64>(FastRecheckDelays)
                                                  : std::span<const u64>(RecheckDelays);
        return delays[std::min<size_t>(checks, delays.size() - 1)];
    }
    // GPU-placed entries (Rt::Entry::gpu_root) within GpuCheckRadius of the camera are also
    // re-captured every GpuCheckEvery frames, at most GpuChecksPerFrame a frame, so a door
    // that swings open does not stay shut in the trace until its next slow re-check.
    static constexpr u64 GpuCheckEvery = 30;
    static constexpr u32 GpuChecksPerFrame = 4;
    static constexpr float GpuCheckRadius = 20.0f;
    u32 gpu_checks_this_frame = 0;
    u64 gpu_checks = 0, gpu_moved = 0; ///< report
    static constexpr u32 MaxSkinnedLogged = 200;
    u32 skinned_logged = 0; ///< "skinned, placed by the GPU" lines so far
    u32 condemned_draw_logged = 0; ///< "a draw of a condemned mesh by another key" lines
    // The game's moving objects (Rt::Entry::movable, docs/RT_SHADOWS.md "Doors and gates from
    // the game's files"): within MovableRadius of the camera an entry is refitted every frame it
    // is drawn, and re-captured every MovableCheckEvery frames for its box (a gate a lever opens
    // can be far off). MovableDraw: the animated object mesh a draw is, else null.
    RtMovableObjects movables;
    static constexpr float MovableRadius = 150.0f;
    static constexpr u64 MovableCheckEvery = 15;
    [[nodiscard]] const RtMovableObjects::Mesh* MovableDraw(const DrawInfo& draw) const;
    [[nodiscard]] const RtMovableObjects::Mesh* MovableEntry(const Rt::Entry& entry) const;
    /// A bounded entry lies where the map files place the object its size matched.
    [[nodiscard]] bool MovablePlaced(const Rt::Entry& entry) const;
    /// The movable table changed: entries whose verdict changed are evicted for a recapture.
    void SortMovables();
    /// Keys whose capture matched a moving object's size but lay away from its placements: no
    /// moving object (cleared with the area).
    std::unordered_set<Rt::DrawKey, Rt::DrawKeyHash> not_movable;
    static constexpr u32 MaxMovableLogged = 200;
    u32 movable_logged = 0;      ///< admission lines so far
    u32 movable_moved_logged = 0; ///< box update lines so far
    u32 movable_rejected_logged = 0;
    u64 movable_admitted = 0, movable_unplaced = 0, movable_refits = 0, movable_moved = 0,
        movable_rejected = 0; ///< report
    static constexpr u64 MaxGpuMovedLogged = 300;
    std::vector<std::array<float, 6>> moved_boxes;
    static constexpr float RecheckTolerance = 0.05f, RecheckRelative = 0.01f;
    // Opaque entries: a re-capture of static geometry reproduces it within ~1 mm (the clip ->
    // world error; captured clip positions carry no jitter). A rocking character's frozen copy
    // moves only 1-3 cm, inside the loose 5 cm above, and rays from the live mesh hit it.
    // Alpha-tested entries keep the loose tolerance: their wind sway is refitted, not a reason
    // to capture them every frame.
    static constexpr float RecheckOpaqueTolerance = 0.005f, RecheckOpaqueRelative = 0.002f;
    std::unique_ptr<RtBuffer> recheck;
    u64 recheck_address = 0;
    u32* recheck_mapped{};
    std::array<bool, RecheckSlots> recheck_busy{};
    u32 recheck_next = 0;
    u32 rechecks_this_frame = 0;
    u64 recheck_matched = 0, recheck_moved = 0;
    u64 probation_ended = 0; ///< character-like entries traced after a matching re-capture
    float recheck_max_matched = 0.0f; ///< largest movement of a matching opaque re-capture, m
    struct RecheckPending {
        u32 entry;
        u32 serial; ///< a reused slot's entry is someone else: the result is dropped
        u32 slot;
        u64 tick;
    };
    std::vector<RecheckPending> rechecks_pending;
    static constexpr u32 WindowRechecksPerFrame = 4;
    u32 window_rechecks_this_frame = 0;
    bool window_recheck_slots_full = false;

    // The menu's picked mesh (BbSettings rt_probe_entry): its draws are counted each frame and
    // logged with the game's raster state, and it is re-captured every ProbeEvery frames, the
    // result logged even when it matches. A copy elsewhere under the same key shows as a move.
    // Denser pieces inside its box are logged too (depth, stencil, draw order), up to
    // ProbeInsideLogged a logged frame. The capture ignores clip z (rt_geometry.comp ToWorld),
    // so these re-captures also measure the clip z/w's offset from the camera's projection: a
    // depth the game pushed back for a far LOD (the picked mesh and ProbeInsideChecked of the
    // pieces inside it, for comparison).
    static constexpr u64 ProbeEvery = 120;
    static constexpr u32 ProbeDrawsLogged = 4, ProbeInsideLogged = 8; ///< per logged frame
    static constexpr u32 ProbeInsideChecked = 3;
    s32 probe_entry = -1;
    u32 probe_draws = 0, probe_twin_draws = 0; ///< this frame's
    u32 probe_inside_logged = 0;                ///< this frame's
    u32 probe_cull = 0;                         ///< the last draw's (DrawInfo::cull)
    u32 frame_draw_number = 0;                  ///< PrepareDraw calls this frame (draw order)
    // Does the trace (NoteTrace) read the G-buffer before or after the picked mesh's draw?
    u32 probe_draw_number = 0;   ///< the picked mesh's first draw this frame (0: none yet)
    u32 trace_draw_number = 0;   ///< draws before this frame's (last) trace
    u32 traces = 0;              ///< this frame's
    bool trace_after_probe = false;
    // Does the picked mesh draw into the depth image the trace reads?
    u32 probe_depth_image = ~0u, trace_depth_image = ~0u;
    void LogProbeDraw(const DrawInfo& draw, u32 entry, const char* what);

    Rt::CachePolicy policy;
    Motion::IndexRangeCache index_ranges;
    std::vector<Capture> captures; ///< this frame's, converted at the next frame start
    u32 clip_used = 0;

    // Animated draws of this frame, converted by RecordDynamic into one shared geometry: world
    // positions in dynamic_world (rewritten every frame; GPU only), indices in a FrameSlots ring.
    struct DynamicCapture {
        u32 store_base; ///< clip buffer
        u32 target;     ///< first vertex in dynamic_world
        u32 count;      ///< vertices, all instances
        std::array<float, 12> clip_to_world;
        bool use_w;
        // Alpha-tested parts: captured outputs -> alpha vertices (from AlphaVertices on).
        u32 attr_base = NoAttributes;
        u32 alpha_select = 0;
        std::array<float, 4> uv_transform{};
        u32 alpha_target = 0;
        /// Held dynamics: first vertex of the mesh's held slot (a second conversion push writes
        /// the same positions there), or ~0u.
        u32 held_target = ~0u;
        /// The draw was over a dynamic budget: only the held slot is converted (the mesh is
        /// traced from the held BLAS at this frame's pose instead of vanishing).
        bool held_only = false;
        /// An alpha part's capture: its index in dynamic_alpha_parts (its box is measured for
        /// the nearest-first plan), else ~0u.
        u32 alpha_part = ~0u;
    };
    // This frame's alpha-tested animated draws: vertices in dynamic_world from DynamicVertices
    // on and in alpha_vertices from AlphaVertices on, indices (local to the draw) in the index
    // arena from budget.indices + slot * DynamicAlphaIndices on.
    struct DynamicAlphaPart {
        u32 vertex_base, vertex_count, index_base, index_count;
        std::optional<Rt::DrawKey> tree_batch{};
    };
    std::vector<DynamicAlphaPart> dynamic_alpha_parts;
    u32 dynamic_alpha_vertices = 0, dynamic_alpha_indices = 0;
    u64 dynamic_alpha_draws = 0; ///< report

    // Admission of the animated alpha-tested draws when they do not all fit the budgets above
    // (docs/RT_SHADOWS.md, "Live alpha parts"). Each draw seen keeps a record by
    // its key: when it was last drawn, its cost, and how far its last converted vertices stood
    // from the camera (the conversion measures each part's box into alpha_bounds; the ring
    // slot's rows are read back FrameSlots frames later). When last frame's draws did not all
    // fit, this frame's plan admits them nearest first within the budgets less a reserve kept
    // for draws not seen last frame; a draw not measured yet goes first, so it is placed once.
    struct LiveAlphaRecord {
        u64 last_seen = 0;      ///< the frame it was last drawn
        u64 pixel_shader = 0;   ///< the probe's description
        u32 vertices = 0, indices = 0, instances = 1;
        float distance = -1.0f; ///< metres from the camera to its box; < 0: not measured yet
        std::array<float, 3> min{}, max{}; ///< its box when measured (`boxed`)
        bool boxed = false;
    };
    static constexpr u64 LiveAlphaForget = 120; ///< frames unseen before a record is dropped
    static constexpr u32 LiveAlphaReserveShift = 3; ///< the reserve: budgets / 8
    std::unordered_map<Rt::DrawKey, LiveAlphaRecord, Rt::DrawKeyHash> live_alpha;
    std::unordered_set<Rt::DrawKey, Rt::DrawKeyHash> live_alpha_admitted; ///< this frame's plan
    bool live_alpha_planned = false; ///< a plan is in force this frame
    u64 live_alpha_plan_refused = 0; ///< draws the plans left out (the 600-frame report)
    /// The alpha parts of each ring slot's frame, by part index: their draw keys (the box
    /// readback updates their records). Each row has the box and space for the shader's
    /// shape sums (rt_geometry.comp Bounds and Shape), with a device twin for the
    /// conversion's atomics.
    std::array<std::vector<Rt::DrawKey>, FrameSlots> live_alpha_keys{};
    std::unique_ptr<RtBuffer> alpha_bounds, alpha_bounds_gpu;
    static constexpr u32 TreeBoundsRows = 64;
    static constexpr u32 AlphaBoundsRows = DynamicAlphaDraws + TreeBoundsRows;
    struct TreeMeasure {
        Rt::DrawKey batch;
        u32 triangles, vertices, row;
        u64 frame;
    };
    struct TreeSample {
        TreeMeasure measure;
        std::array<float, 6> box;
    };
    std::array<std::vector<TreeMeasure>, FrameSlots> tree_measures;
    std::vector<TreeSample> tree_samples;
    u64 tree_match_frame = 0;
    std::array<float, 3> live_alpha_camera{}; ///< the camera the last frame's draws were seen from
    bool live_alpha_camera_valid = false;
    /// The capture policy's skips this frame (static draws not admitted: unstable, condemned,
    /// the frame cap, the cache full), for the path probe when the pixel shows a surface no
    /// trace holds (DescribeAt). Cleared at frame start; the first MaxFrameSkips kept.
    struct SkippedDraw {
        u64 shader, pixel_shader;
        u32 triangles, vertices, instances;
        const char* why;
    };
    static constexpr size_t MaxFrameSkips = 64;
    std::vector<SkippedDraw> frame_skips;
    void NoteSkipped(const DrawInfo& draw, const char* why);
    /// Start of a frame: this frame's plan (none when last frame's draws all fit).
    void PlanLiveAlpha();
    /// Records the draw for the next plan; false when this frame's plan leaves it out.
    bool AdmitLiveAlpha(const DrawInfo& draw, u32 total_vertices, u32 index_room);
    /// The ring slot's parts' boxes, converted FrameSlots frames ago: their records' distances.
    void ReadAlphaBounds(u32 slot);
    /// The slot's box rows between the host copy and the device twin (the conversion's atomics
    /// run on the device): in before the conversion, out after it.
    void RecordAlphaBoundsCopy(u32 slot, size_t parts, bool to_device);
    std::vector<DynamicCapture> dynamic_captures;
    struct RefitCapture {
        u32 entry;
        u32 store_base; ///< clip buffer
        std::array<float, 12> clip_to_world;
        bool use_w;
    };
    std::vector<RefitCapture> refit_captures; ///< this frame's, converted by RecordDynamic
    std::vector<u32> refits_ready;            ///< converted this frame (Refits)
    u32 refit_triangles = 0;                  ///< this frame
    u64 refit_count = 0, refit_total = 0;     ///< report: entries and triangles refitted
    /// Per entry: frame + 1 of its last queued refit. One refit per entry a frame: an entry
    /// drawn twice (a character part in two passes) would queue two updates of one BLAS in
    /// one build command, which the spec forbids (src/dst overlap between infos) and which
    /// faults the GPU.
    std::vector<u64> refit_queued;
    u64 refit_duplicates = 0; ///< report
    bool RefitQueued(u32 entry) {
        if (refit_queued.size() <= entry) {
            refit_queued.resize(size_t(entry) + 1, 0);
        }
        if (refit_queued[entry] == frame + 1) {
            ++refit_duplicates;
            return true;
        }
        refit_queued[entry] = frame + 1;
        return false;
    }
    /// Refits' counters (rt_geometry.comp RefitHeld): vertices kept from the last frame (not
    /// finite), vertices inactive since the build; their values at the last report.
    std::unique_ptr<RtBuffer> refit_held;
    std::array<u32, 2> refit_held_last{};
    const volatile u32* refit_held_mapped() const {
        return static_cast<const volatile u32*>(refit_held->mapped);
    }
    std::unique_ptr<RtBuffer> dynamic_world, dynamic_index;
    u32* dynamic_index_mapped{};
    std::array<u64, FrameSlots> dynamic_ticks{};
    /// Held dynamics: per animated mesh (its key without placement) the held arena range its
    /// last converted pose lives in. Indices are stored rebased into the arena, ready to append
    /// (RecordDynamic) on frames the mesh is not drawn. Two copies of one mesh (two identical
    /// enemies) share a slot: the one drawn last holds it.
    struct HeldMesh {
        u32 vertex_base, vertex_count;
        std::vector<u32> indices;
        u64 last_drawn = 0;   ///< last frame the slot's conversion was refreshed (expiry, eviction)
        u64 last_dynamic = 0; ///< last frame the mesh was in the dynamic BLAS (the append skips it)
        u32 shader, pixel_shader; ///< diagnostics (eviction log)
        u64 root = 0;      ///< DrawInfo::character_root of its last draw (0: none)
        u64 last_seen = 0; ///< last frame PrepareDynamic met the mesh, within budget or not
        u32 pose_instances = 0; ///< real instance count of the captured skinned draw
        u32 poses_checked = 0;
        u64 last_overlap_check = 0;
        bool overlap_retried = false;
        std::vector<bool> overlapping_poses;
        std::array<float, 36> camera{}; ///< the camera constants (floats 180-215) then
    };
    // A held copy is for a mesh the game culled, which only a camera move does. A mesh not
    // drawn while the camera stood still (a headpiece taken off), or while its character's
    // root was drawn without it, was removed: the copy goes. Within
    // StillCameraMove m and StillCameraTurn (largest clip-row change, relative) the camera
    // stood still; after RemovedAfter frames (a mesh missing one frame keeps its copy).
    static constexpr float StillCameraMove = 0.02f, StillCameraTurn = 0.01f;
    static constexpr u64 RemovedAfter = 2;
    /// Root bones (DrawInfo::character_root: one character's skeleton) of this frame's
    /// animated draws, cleared at OnFrameStart.
    std::vector<u64> frame_roots;
    struct PoseSpan {
        u32 first, count;
    };
    std::vector<PoseSpan> live_pose_spans;
    std::unordered_set<Rt::DrawKey, Rt::DrawKeyHash> live_pose_draws, previous_live_pose_draws;
    u64 last_live_pose_arrival = 0;
    static constexpr u64 PoseRetryCooldown = 15;
    u32 held_removed_logged = 0; ///< "copy dropped" lines so far
    std::unordered_map<Rt::DrawKey, HeldMesh, Rt::DrawKeyHash> held;
    Rt::RangeAllocator held_space{HeldVertices};
    u32 held_index_total = 0; ///< indices of all held meshes (bounds a frame's append)
    std::unique_ptr<RtBuffer> held_world, held_index;
    u32* held_index_mapped{};
    u64 held_appended = 0, held_unheld = 0; ///< report: triangles appended, draws not held
    u64 held_evicted = 0;     ///< report: culled copies evicted under arena pressure
    u32 held_evict_logged = 0; ///< per report window
    u64 held_overflow = 0;    ///< report: over-budget draws traced from their held copy
    /// BB_RT_HELD_BOUNDS=1 (docs/RT_SHADOWS.md, "Look-back slowdowns"): every appended held
    /// copy's world box, longest triangle edge and triangles over HeldLongEdge, measured by
    /// rt_geometry.comp (use_w bit 3) over the frame's held index list and read back when the
    /// ring slot comes round (ReadHeldBounds). A diagnostic for held copies whose stretched
    /// triangles slow every ray down.
    struct HeldMeasure {
        u64 frame;
        u64 culled; ///< frames since its mesh was drawn (0: this frame's over-budget draw)
        u32 shader, pixel_shader, vertices, triangles;
        u32 row;
    };
    struct HeldExtreme {
        float value = 0.0f;
        HeldMeasure copy{};
        std::array<float, 6> box{}; ///< min xyz, max xyz
    };
    static constexpr u32 HeldBoundsRows = 256;   ///< measured copies a frame (8 words each)
    static constexpr float HeldLongEdge = 4.0f;  ///< m (rt_geometry.comp HeldLongEdge)
    static constexpr float HeldWideCopy = 10.0f; ///< m on its longest axis: a character is ~3
    /// The rows (8 words a copy) on the host, initialised by the CPU, and their device twin
    /// the atomics hit (host atomics cost milliseconds a frame).
    std::unique_ptr<RtBuffer> held_bounds, held_bounds_gpu;
    struct PoseMeasure {
        Rt::DrawKey mesh;
        u64 last_drawn;
        u32 instance, row;
    };
    struct HeldBoundsBatch {
        std::vector<HeldMeasure> diagnostics;
        std::vector<PoseMeasure> poses;
        u32 live_first = 0, live_count = 0;
    };
    std::array<HeldBoundsBatch, FrameSlots> held_measures;
    bool held_bounds_diagnostics = false;
    /// The slot's measures (its frame's GPU work waited for): window counters, big copies logged.
    void ReadHeldBounds(u32 slot);
    u64 held_measured = 0, held_wide = 0, held_long_copies = 0, held_long_triangles = 0;
    HeldExtreme held_widest, held_longest;
    u32 held_big_logged = 0; ///< per report window
    u32 dynamic_vertices = 0, dynamic_indices = 0; ///< this frame
    /// The animated meshes' BLAS updated in place while the same meshes are drawn
    /// (RtDynamicGeometry::update): a hash of this frame's index values so far, the last
    /// recorded frame's, and the updates since the last frame recorded for a full build
    /// (an updated tree loosens as the poses move away from its build's; a build also lets
    /// vertices that were not finite back in). BB_RT_DYNAMIC_REFIT=0: built every frame.
    static constexpr u32 DynamicUpdatesAtMost = 15;
    u64 dynamic_topology = 0, dynamic_recorded_topology = 0;
    u32 dynamic_updates = 0;
#ifndef BB_PT_PUBLIC
    void RecordLayoutStats(bool refit_enabled, bool update);
    struct DynamicLayoutStats {
        // Per-draw index fingerprint, vertex and index counts, instance count, and draw key.
        using Draw = std::array<u64, 4>;
        std::vector<Draw> draws, previous_draws;
        u64 previous_frame = 0, first_frame = 0;
        u32 previous_vertices = 0, previous_indices = 0;
        u32 map = 0, loads = 0;
        int time = -1;
        u32 records = 0, updates = 0, refresh = 0, refit_off = 0, no_prior = 0, counts = 0;
        u32 topology = 0, unordered = 0, unordered_with_key = 0;
    } layout_stats;
#endif
    // Report every 600 frames: draws and triangles captured, draws over the budget, alpha-tested
    // draws left out (they need the alpha test on hits).
    u64 dynamic_draws = 0, dynamic_triangles = 0, dynamic_capped = 0, dynamic_alpha = 0;
    // Textures at ray hits for them: this frame's rows; report: draws with a texture, with a
    // blended layer left out (weight > 0), and the pixel shaders of those without.
    u32 dynamic_surfaces = 0;
    u64 dynamic_textured = 0, dynamic_overlay = 0, dynamic_overlay_left = 0;
    struct DynamicSurfaceSeen {
        u64 ps;
        u32 layer, overlay_layer;
        std::array<float, 3> tint;
        float overlay;
        u64 draws;
    };
    std::vector<DynamicSurfaceSeen> dynamic_seen; ///< report: textured draws by texture
    std::vector<u64> dynamic_pixel_shaders; ///< report: of animated draws (frozen copies probe)
    std::vector<std::pair<u64, u64>> dynamic_untextured; ///< pixel shader, draws

    // RT alpha test: captured outputs of this frame's new alpha entries (four vec4 per vertex),
    // their alpha vertices (u, v, factor; vec4 per vertex) and the table shadow rays read.
    /// Captured vertices a frame, and the alpha vertex arena (evicted space is reused).
    static constexpr u32 AlphaCaptureVertices = 1u << 20;
    std::unique_ptr<RtBuffer> attributes, alpha_vertices, alpha_table;
    u32* alpha_table_mapped{};
    u32 attr_used = 0;          ///< this frame, output pairs
    Rt::RangeAllocator alpha_space{AlphaVertices}; ///< alpha vertex arena (evicted space reused)
    u64 alpha_entries = 0, alpha_full = 0; ///< report
#ifndef BB_PT_PUBLIC
    static constexpr u64 AlphaRetryFrames = 2;
    static constexpr size_t AlphaRetryKeys = 256;
    struct AlphaRetry {
        u64 first, last;
    };
    std::unordered_map<Rt::DrawKey, AlphaRetry, Rt::DrawKeyHash> alpha_retry_pending;
    bool retry_alpha = false;
    u64 alpha_cap_transient = 0, alpha_cap_oversize = 0, alpha_cap_resource = 0;
    u64 alpha_cap_arena = 0, alpha_cap_movable = 0;
    u64 alpha_retry_started = 0, alpha_retry_recovered = 0, alpha_retry_timed_out = 0;
    u64 alpha_retry_unseen = 0, alpha_retry_expired = 0, alpha_retry_cancelled = 0;
    u64 alpha_retry_full = 0, alpha_retry_other_fallback = 0;
#endif
    // Textures at ray hits: texture coordinates (float2 per vertex) of opaque entries whose
    // albedo is reproduced (DynamicPairs per vertex for a program's raw inputs), and the table
    // the RT passes read (SurfaceTable). A city area fills most of it (programs take
    // DynamicPairs pairs a vertex), and at EvictNearFill even entries near the camera are
    // evicted. Must match SurfaceDynamicBase in rt_bounce.comp.
    static constexpr u32 SurfaceVertices = 1u << 26;
    std::unique_ptr<RtBuffer> surface_vertices, surface_table;
    u32* surface_table_mapped{};
    Rt::RangeAllocator surface_space{SurfaceVertices}; ///< texture coordinates (reused)
    u64 surface_entries = 0, surface_full = 0, surface_deferred = 0; ///< report
    /// Report: alpha entries with their colour (rows on their alpha vertices), with a colour at
    /// other coordinates than the alpha test's (left out); dynamic alpha parts with colour.
    u64 alpha_coloured = 0, alpha_coords_differ = 0, dynamic_alpha_coloured = 0;
    u64 dynamic_alpha_leaves = 0; ///< animated alpha parts of map pieces (foliage), for the log
    /// Report: animated draws, alpha parts with an albedo program; alpha parts whose program
    /// reads inputs the alpha capture does not hold.
    u64 dynamic_programs = 0, dynamic_alpha_programs = 0, dynamic_program_inputs = 0;
    size_t ProgramRow(u32 slot, u32 draw) const;
    /// Static entries' albedo programs (map pieces such as blended terrain): one set of
    /// ProgramRows per distinct program (ops with this draw's constants, textures' layers),
    /// after the frame slots' program rows; kept until the area changes. Empty: all used.
    static constexpr u32 StaticPrograms = 1024;
    std::optional<size_t> StaticProgram(const DrawInfo::Surface& surface);
    std::unordered_map<u64, u32> static_programs; ///< program hash -> index
    /// Report: static entries with a program, without (no room).
    u64 surface_programs = 0, surface_programs_full = 0;
    void WriteProgram(size_t row, const DrawInfo::Surface& surface, std::array<u32, 4> slots);

    // Clip -> world of the last constants seen (G-buffer draws of a frame share one camera).
    std::array<float, 36> last_camera{}; ///< floats 180-215
    std::array<float, 12> last_matrix{};
    bool last_use_w = true;
    bool last_valid = false;

    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;

    u64 frame = 0;
    u64 generation = 1;
    u32 map = 0;       ///< the area: the load's single map at first (kept while neighbours
                       ///< join), then the map the camera stands in (`standing`); 0: none yet
    u32 map_loads = 0; ///< runtime_map_loads when map was taken
    u32 runtime_map = 0; ///< the game's own map last taken as the area (the load's, or named later)
    int map_time = -1;   ///< `map`'s light set (runtime_map_light_set)
    RtStandingMap standing;
    u32 standing_candidate = 0, standing_votes = 0; ///< another map's answers in a row
    u64 camera_frame = 0; ///< the frame a draw last gave `last_camera`
    bool neighbour_logged = false;
    u32 report_entries = 0;
    bool report_active = false;
};

} // namespace Vulkan
