// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: acceleration structures over the RT geometry cache.
//
// One BLAS per cache entry, built once when the entry's world positions are ready (capped per
// frame) into a staging ring, then compacted into storage chunks allocated as needed. The TLAS
// holds one identity instance per BLAS (custom index = entry index) and is rebuilt only when
// its instances change. An area change (cache generation) drops everything. Consumers read
// Current() once per frame and never touch entries.
//
// Merged static BLAS (docs/RT_SHADOWS.md, "Merged static BLAS"): the static opaque entries of
// a cell of the world (cell_metres a side) also go into one BLAS with a geometry per entry,
// and the TLAS holds that one instance in place of theirs. A ray then enters one tree instead
// of dozens of overlapping per-entry boxes. In the shaders a hit's entry is custom index +
// geometry index; per-entry BLAS have geometry 0, so the formula holds for both.

#pragma once

#include <array>
#include <deque>
#include <span>
#include <string>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#ifndef BB_PT_PUBLIC
#include "video_core/renderer_vulkan/rt_glass_coverage.h"
#endif
#include "video_core/renderer_vulkan/rt_range_allocator.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;
class RtGeometryCache;
class RtMeshMarks;
struct RtBuffer;
struct RtDynamicGeometry;
namespace Rt {
struct Entry;
}

class RtAccel {
public:
    RtAccel(const Instance& instance, Scheduler& scheduler, RtGeometryCache& cache);
    ~RtAccel();

    [[nodiscard]] bool Enabled() const noexcept { return enabled; }

    /// How the TLAS holds one cache entry, for the picking probe: in a merged cell, as a
    /// per-entry instance, with the glass mask, flagged out, or "NO BLAS". The last is an
    /// absence no entry flag shows.
    [[nodiscard]] std::string Status(u32 entry) const;

    /// Watches the cached meshes around the known lamps: boxes within 1 m of a lamp and under
    /// 4 m across (lantern housings, posts, sconces). Call now and then with the lamps'
    /// positions; every TLAS build then logs a watched entry's Status when it changes, which
    /// shows why a housing left the scene and stopped blocking its lamp.
    void WatchLamps(const std::vector<std::array<float, 4>>& lamps);
    /// A G-buffer draw this frame. Logged when its model (index count, vertex count) matches
    /// a watched entry that is flagged gone, to show what draws the model meanwhile.
    void NoteDrawOfWatched(u64 frame, u32 vs, u32 ps, u32 index_count, u32 vertex_count,
                           u32 instances, const char* outcome);

    /// TLAS instance masks. Alpha-tested: non-opaque, the ray tests the alpha (entry.alpha).
    /// Alpha unknown: alpha-tested without alpha vertices, left out of shadow and bounce rays.
    static constexpr u32 MaskOpaque = 0x1, MaskAlphaTested = 0x2, MaskAlphaUnknown = 0x4;
    /// The animated meshes (characters): opaque parts and alpha-tested parts (hair, capes).
    /// Their own bits let a ray trace characters alone or leave them out.
    static constexpr u32 MaskDynamic = 0x8, MaskDynamicAlpha = 0x10;
    /// Glass (docs/RT_SHADOWS.md, "Glass in the TLAS"): the meshes marked Glass (window and
    /// door panes, lamp cases). Shadow and lamp rays pass through; bounce and reflection rays
    /// hit it, so its glow in the picture lights the room.
    static constexpr u32 MaskGlass = 0x20;

    /// Sets the full list of cache entries marked Glass in cache generation `generation`.
    /// Other placements of a marked mesh count as glass too, except forward panes.
    /// Tracks explicit tinted-window marks on forward panes for their TLAS masks.
    bool SetMarkedGlass(u64 generation, const std::vector<u32>& glass, std::span<const u32> marks);
    /// Per cache entry: 1 = glass (the marked meshes and their other placements).
    [[nodiscard]] const std::vector<u8>& MarkedGlassEntries() const noexcept {
        return marked_glass;
    }
#ifndef BB_PT_PUBLIC
    [[nodiscard]] const Rt::GlassCoverage& GlassCoverage() const noexcept {
        return glass_coverage;
    }
    [[nodiscard]] bool GlassCoveragePending() const noexcept {
        return glass_changed;
    }
#endif
    /// "Light through glass". Off: the marked glass stays opaque.
    void SetGlassThrough(bool through) {
        glass_changed |= through != glass_through;
        glass_through = through;
    }

    /// Start of a frame, after RtGeometryCache::OnFrameStart: builds BLAS for newly converted
    /// entries and the TLAS when the set changed.
    void OnFrameStart(const RtMeshMarks* marks = nullptr);

    /// After the G-buffer pass (before tracing): rebuilds the BLAS of this frame's animated
    /// meshes, refits the BLAS of the swaying entries (RtGeometryCache::Refits) and rebuilds
    /// the TLAS. An empty `geometry` removes the animated meshes.
    void BuildDynamic(const RtDynamicGeometry& geometry);
    /// Logs, every 600th call, how many TLAS instance boxes rays from `camera` cross; each is a
    /// BLAS a ray's traversal may enter (docs/RT_SHADOWS.md, "Performance").
    void ReportOverlap(const std::array<float, 3>& camera);
    /// TLAS custom index of the animated meshes' instance (others: the cache entry index).
    static constexpr u32 DynamicCustomIndex = 0xffffff;
    /// TLAS custom index of the held animated meshes' instance: culled meshes frozen at their
    /// last pose (RtGeometryCache's held arena). Hits occlude like characters; SurfaceHeld in
    /// rt_bounce.comp shades them without this frame's draws.
    static constexpr u32 HeldCustomIndex = 0xfffffe;
    /// An instance's SBT record offset carries its entry's raster state (Rt::RasterCullBack,
    /// RasterFrontCw; HiddenLayer in rt_bounce.comp). A merged instance carries this bit
    /// instead, and the shader reads each entry's state from the raster table.
    static constexpr u32 RasterMerged = 4;
    /// Address of the raster table: one u32 of Rt::Entry::raster per cache entry, host
    /// visible. 0 when off.
    [[nodiscard]] u64 RasterTableAddress() const noexcept;

    struct Frame {
        vk::AccelerationStructureKHR tlas{};
        u64 generation = 0; ///< changes when the TLAS is rebuilt
        u32 instances = 0;
        bool valid = false;
    };
    /// Device address of the TLAS (one object for the session, rebuilt in place); 0 when off.
    [[nodiscard]] u64 TlasAddress() const noexcept {
        return tlas_address;
    }
    [[nodiscard]] Frame Current() const noexcept {
        return {tlas ? *tlas : vk::AccelerationStructureKHR{}, tlas_generation, tlas_instances,
                tlas && tlas_instances > 0};
    }

private:
    /// Storage for compacted and updatable BLAS. Space freed by eviction is reused.
    struct Chunk {
        std::unique_ptr<RtBuffer> buffer;
        Rt::RangeAllocator space;
    };
    struct Blas {
        vk::UniqueAccelerationStructureKHR handle;
        u64 address = 0;
        u64 update_scratch = 0; ///< updatable BLAS only (refitted entries): an update's scratch
        u64 build_scratch = 0;  ///< updatable BLAS only: a refit rebuild's scratch (RefitBlas)
        vk::BuildAccelerationStructureFlagsKHR flags{}; ///< of its build (an update must match)
        /// Its place in chunk storage (null until compacted), given back on eviction.
        Chunk* storage = nullptr;
        u64 storage_offset = 0, storage_size = 0;
        /// Refitted entries: the other copy of the ping-pong pair. A refit writes the copy no
        /// recent TLAS references and the copies swap, so a tree is never rewritten while a
        /// frame in flight may traverse it. Rewriting one in place can hang traversal.
        vk::UniqueAccelerationStructureKHR spare_handle;
        u64 spare_address = 0; ///< 0: no spare, refits rebuild in place
        Chunk* spare_storage = nullptr;
        u64 spare_offset = 0, spare_size = 0;
#ifndef BB_PT_PUBLIC
        u64 foliage_write_frame = 0, foliage_build_frame = 0;
#endif
    };
    void RefitBlas();
    void Reset();
    /// Returns true when a reused slot's BLAS was rebuilt, so the TLAS must follow. Appended
    /// BLAS show in blas.size() instead.
    bool BuildBlas();
    void Compact();
    std::optional<u64> AllocateStaging(u64 size);
    struct CompactedPlace {
        vk::Buffer buffer;
        u64 offset;
        Chunk* chunk;
        u64 size; ///< aligned (what Free gives back)
    };
    std::optional<CompactedPlace> AllocateCompacted(u64 size);
    // Merged static BLAS.
    struct MergeState {
        int cell = -1;         ///< the cell the entry was assigned to (-1: none yet)
        bool eligible = false; ///< last frame's verdict (MergeEligible)
        bool live = false;     ///< in its cell's current merged BLAS: no per-entry instance
        u8 flips = 0;          ///< times it left the set while live; unstable entries stay out
        u32 serial = 0;        ///< the entry's serial when `cell` was assigned (slot reuse)
#ifndef BB_PT_PUBLIC
        u32 foliage_marks = 0; ///< mark word when eligible
#endif
        Chunk* positions = nullptr; ///< kept copy of its world positions (the cache ring is reused)
        u64 positions_offset = 0, positions_size = 0;
    };
    struct MergeCell {
        std::array<int, 3> coord{};
        bool foliage = false;
        vk::UniqueAccelerationStructureKHR handle;
        u64 address = 0;                     ///< 0: no merged BLAS live
        std::unique_ptr<RtBuffer> transient; ///< the build's own buffer, until compacted
        /// Compacted: its own buffer too. A rebuilt cell rarely fits the hole its last build
        /// left in chunk storage, so every rebuild would add a chunk.
        std::unique_ptr<RtBuffer> compacted;
        u64 storage_size = 0;                ///< compacted: its size
        u32 query = 0;                       ///< compacted-size query of the build (NoQuery: none)
        u64 build_tick = 0;
        std::vector<u32> members;            ///< entries in the current BLAS, ascending
        u32 base = 0;                        ///< its instance's custom index: the lowest member
        u32 triangles = 0;
        std::array<float, 3> min{}, max{};   ///< the members' boxes (ReportOverlap)
        u32 adds = 0, removes = 0;           ///< this frame: eligible not live, live not eligible
        u32 builds_adds_seen = 0;            ///< last frame's adds (a change restarts the wait)
        u64 retry_after = 0;                 ///< frame: a build too big for the scratch waits
        u64 built_frame = 0;                 ///< frame of its last build (MergeRemovalCooldown)
        u64 last_change = 0, first_pending = 0; ///< frames (when `adds` changed, became > 0)
        u32 builds = 0;
    };
    [[nodiscard]] bool MergeEligible(u32 entry, const Rt::Entry& e) const;
    int CellOf(const Rt::Entry& e, bool foliage);
#ifndef BB_PT_PUBLIC
    [[nodiscard]] bool FoliageMergeEligible(u32 entry, const Rt::Entry& e, u32 marks) const;
    bool RetireStaleFoliage(const RtMeshMarks* marks, bool check_marks);
    void ReportFoliageMerge() const;
    bool merge_foliage = false;
    bool merge_foliage_cells_live = false;
#endif
    std::optional<CompactedPlace> AllocatePositions(u64 size);
    /// Frame start, after BuildBlas: assigns cells, builds one cell whose set settled or lost
    /// a member, compacts finished builds. True: the TLAS must be rebuilt.
    bool MergeFrame(const RtMeshMarks* marks);
    void BuildMergedCell(u32 cell);
    bool CompactMerged();
    void RetireMergedBlas(MergeCell& cell);
    void ReportMerged();
    /// Entries the cache evicted: their BLAS leave the TLAS now; the handles and chunk space
    /// follow once no frame in flight references them. True: the TLAS must be rebuilt.
    bool RetireEvicted();
    void FreeRetired();
    bool UpdateHidden(const RtMeshMarks* marks);
    [[nodiscard]] bool IsMarkedHidden(u32 entry) const;
    void BuildTlas();
    void Report();
    /// The hang probe (RtBreadcrumbs::describe_ray): the entries whose box the ray crosses.
    void DescribeRay(const float* origin, const float* direction, float t_max) const;

    const Instance& instance;
    Scheduler& scheduler;
    /// Not const: build notes flow back (NoteBuildRecorded frees the cache's world ring).
    RtGeometryCache& cache;
    bool enabled = false;

    /// TLAS instance lists in flight: up to two TLAS builds a frame (frame start, BuildDynamic).
    static constexpr u32 InstanceSlots = 8;
    static constexpr u32 MaxInstances = 16384; ///< = Rt::Budget::entries
    /// New BLAS are built here, compacted into chunks once their size query is back, and their
    /// space reused in order (docs/RT_SHADOWS.md, "RT memory").
    static constexpr u64 StagingBytes = 96ull << 20;
    static constexpr u64 ChunkBytes = 64ull << 20;
    static constexpr u32 QueryCount = 4096;
    static constexpr u64 ScratchBytes = 64ull << 20;
    static constexpr u32 BuildsPerFrame = 64;
    static constexpr u64 TrianglesPerFrame = 600000;

    std::unique_ptr<RtBuffer> staging, scratch, tlas_buffer, tlas_scratch, instances;
    u64 staging_head = 0;
    struct Staged {
        u32 blas;
        u64 offset, size;   ///< in staging
        u32 query;
        u64 tick;           ///< the build's
        u64 copy_tick = 0;  ///< the compacting copy's (0: not copied yet)
        vk::UniqueAccelerationStructureKHR old; ///< the staging BLAS, until the copy is done
    };
    std::deque<Staged> staged; ///< build order
    u32 next_query = 0;
    vk::UniqueQueryPool queries;
    std::vector<std::unique_ptr<Chunk>> chunks;
    struct Retired {
        vk::UniqueAccelerationStructureKHR handle;
        Chunk* chunk;
        u64 offset, size;
        u64 tick;
    };
    std::deque<Retired> retired; ///< evicted BLAS cooling until no frame in flight uses them
    u64 retired_count = 0;       ///< report
    u64 compacted_bytes = 0, compacted_from = 0; ///< report: after, before compaction
    u64 updatable_bytes = 0, updatable_triangles = 0; ///< report: built in place, never compacted
    bool staging_full_logged = false;
    u64 scratch_alignment = 256;
    /// Added to every BLAS build: eAllowDataAccess with position fetch (RT lamp bounce).
    vk::BuildAccelerationStructureFlagsKHR blas_flags{};

    std::vector<Blas> blas; ///< index = cache entry index
    /// Entry::serial each slot's state was built for. A mismatch means the slot was reused: the
    /// old BLAS retires (RetireEvicted) and the new entry's is built afresh (BuildBlas).
    std::vector<u32> built_serial;
    std::vector<MergeState> merge; ///< index = cache entry index (MergeFrame)
    // The lamp-housing watch (WatchLamps, NoteDrawOfWatched): the watched entries, each one's
    // Status at the last build; each log kind is capped for the session.
    static constexpr size_t MaxWatched = 64;
    static constexpr u32 MaxWatchLinesLogged = 400;
    std::vector<u32> watched;
    std::vector<std::string> watched_status;
    u32 watch_logged = 0;      ///< status changes logged
    u32 draw_watch_logged = 0; ///< draws of a gone entry's model logged
    /// After a TLAS build: a watched entry whose Status changed is logged.
    void ReportWatched();
    std::vector<MergeCell> cells;
    std::unordered_map<u64, int> cell_index; ///< packed coord -> cells index
    std::vector<std::unique_ptr<Chunk>> position_chunks; ///< kept world positions
    std::unique_ptr<RtBuffer> merge_scratch, raster_table;
    vk::UniqueQueryPool merge_queries;
    u32 merge_next_query = 0;
    std::deque<std::pair<std::unique_ptr<RtBuffer>, u64>> retired_buffers; ///< transient, tick
    bool merge_enabled = false;
    float cell_metres = 64.0f;
    bool merge_scratch_logged = false;
    u64 positions_bytes = 0, merged_bytes = 0;
    u64 merge_builds = 0, merge_builds_added = 0, merge_builds_removed = 0,
        merge_builds_waited = 0;
    u64 merge_ghosts = 0; ///< reused slots whose old entry was still a live member (MergeFrame)
    static constexpr u64 MergeStableFrames = 60; ///< no change in a cell's set this long
    /// Flips (left the set while live) from which an entry stays a per-entry instance.
    static constexpr u8 MergeFlipsUnstable = 3;
    static constexpr u64 MergeMaxWait = 600;     ///< a set that never settles builds anyway
    /// A cell's removals wait this long after its last build, so a burst of them rebuilds a
    /// large cell once rather than on consecutive frames. Meanwhile the cell's merged BLAS
    /// still traces the removed members.
    static constexpr u64 MergeRemovalCooldown = 30;
    static constexpr u32 MergeQueries = 64;
    static constexpr u64 PositionChunkBytes = 64ull << 20;
    static constexpr u64 MergeScratchMax = 512ull << 20;
    u64 built_triangles = 0;
    bool arena_full_logged = false;
    u64 cache_generation = 0;
    u64 dynamic_version = 0; ///< RtGeometryCache::DynamicVersion of the current TLAS
    /// The dynamic BLAS's build flags (its updates must repeat them) and the counts of its
    /// last build or update: RtDynamicGeometry::update asks for an update in place, done when
    /// the BLAS is live with those counts.
    vk::BuildAccelerationStructureFlagsKHR dynamic_flags{};
    u32 dynamic_built_vertices = 0, dynamic_built_indices = 0;

    vk::UniqueAccelerationStructureKHR tlas;
    u64 tlas_address = 0;
    u64 tlas_generation = 0;
    u32 tlas_instances = 0;
    std::vector<u32> replaced_tree_entries; ///< sorted cache indices omitted in the current TLAS
    std::array<u64, InstanceSlots> instance_ticks{};
    u64 tlas_builds = 0;

    // Animated meshes: one BLAS, rebuilt (fast build) every frame they are drawn.
    std::unique_ptr<RtBuffer> dynamic_buffer, dynamic_scratch;
    vk::UniqueAccelerationStructureKHR dynamic_blas;
    u64 dynamic_address = 0;
    u32 dynamic_triangles = 0;
    bool dynamic_live = false; ///< the TLAS holds the dynamic BLAS
    // Held dynamics: culled animated meshes at their last pose (one BLAS over the cache's held
    // arena, rebuilt every frame any are held).
    std::unique_ptr<RtBuffer> held_buffer, held_scratch;
    vk::UniqueAccelerationStructureKHR held_blas;
    u64 held_address = 0;
    u32 held_triangles = 0;
    bool held_live = false;
    // Alpha-tested parts of animated meshes (hair, capes): one BLAS, one geometry per draw.
    std::unique_ptr<RtBuffer> dynamic_alpha_buffer, dynamic_alpha_scratch;
    vk::UniqueAccelerationStructureKHR dynamic_alpha_blas;
    u64 dynamic_alpha_address = 0;
    u32 dynamic_alpha_custom = 0; ///< TLAS custom index (alpha table rows)
    bool dynamic_alpha_live = false;
    void BuildDynamicAlpha(const RtDynamicGeometry& geometry);
    u64 overlap_calls = 0; ///< ReportOverlap
    std::unique_ptr<RtBuffer> refit_scratch;
    /// Refits are out-of-place updates (update scratch), full rebuilds only without a spare
    /// copy (build scratch, larger): room for ~1 M triangles a frame either way.
    static constexpr u64 RefitScratchBytes = 128ull << 20;
    u64 refitted_triangles = 0; ///< last refit batch (report)
    /// The last refit batches, for the device-fault report (RtBreadcrumbs::describe_refits):
    /// which BLAS the GPU was rewriting when it faulted.
    struct RefitRecord {
        u64 frame;
        u32 entry, triangles, vertices;
        u64 src, dst, scratch;
        bool update;
    };
    std::deque<RefitRecord> refit_history; ///< newest last
    void DescribeRefits() const;
    u64 frame = 0;
    // Pauses: what each recent frame built, logged when a frame start comes late.
    struct FrameWork {
        u64 blas_triangles = 0;  ///< per-entry BLAS builds recorded
        u32 blas_builds = 0;
        u32 merged_triangles = 0; ///< the merged cell built (0: none)
        int merged_cell = -1;
        bool merged_removal = false;
        bool tlas = false;
    };
    std::array<FrameWork, 4> recent_work{}; ///< by frame % 4
    double last_frame_start = 0.0;          ///< steady clock, ms (0: none yet)
    double typical_ms = 0.0;                ///< frames under HitchMs, averaged (~64 frames)
    u32 hitches_logged = 0;
    void NoteHitch();
    u32 report_blas = 0;
    std::vector<u32> marked_hidden; ///< sorted cache indices excluded from the TLAS
    std::vector<u32> hidden_snapshot; ///< reused storage for the next frame
    std::vector<u8> marked_glass; ///< per cache entry: 1 = glass (SetMarkedGlass)
#ifndef BB_PT_PUBLIC
    Rt::GlassCoverage glass_coverage;
    std::vector<u32> marked_glass_indices;
    std::vector<u8> glass_merged_cells;
#endif
    std::vector<u8> marked_tinted_panes; ///< per cache entry: 1 = explicitly tinted forward pane
    bool glass_changed = false;    ///< rebuild the TLAS at the next frame start
    bool glass_through = true;     ///< SetGlassThrough
};

} // namespace Vulkan
