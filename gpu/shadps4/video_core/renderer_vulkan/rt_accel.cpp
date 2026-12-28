// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_accel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <fmt/format.h>

#include "bbport_sampler.h"
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/rt_breadcrumbs.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_forward_pane.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/renderer_vulkan/rt_mesh_marks.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#ifndef BB_PT_PUBLIC
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_foliage_merge_policy.h"
#endif

namespace Vulkan {

namespace {

constexpr u64 AlignUp(u64 value, u64 alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

constexpr u32 BytesPerWorld = 12; // RtGeometryCache world positions (float3)
constexpr u32 NoQuery = ~0u;      // a BLAS build without a compacted-size query
constexpr float FoliageCellMetres = 16.0f;

// BB_RT_NO_REFIT=1 skips the swaying foliage's BLAS refits, so those BLAS keep the positions
// of their build. A hang test (docs/RT_SHADOWS.md, "GPU hang on load").
bool NoRefit() {
    static const bool v = [] {
        const char* env = std::getenv("BB_RT_NO_REFIT");
        return env && std::atoi(env) != 0;
    }();
    return v;
}

// BB_RT_DYNAMIC_REFIT=0: the animated meshes' BLAS is built anew every frame instead of
// updated in place (an A/B for the build's cost and the trace's).
bool DynamicRefit() {
    static const bool v = [] {
        const char* env = std::getenv("BB_RT_DYNAMIC_REFIT");
        return !env || std::atoi(env) != 0;
    }();
    return v;
}

// BB_RT_REFIT_REBUILD=1: the out-of-place refits build the spare copy from scratch (build
// mode, build scratch) instead of updating it from the current tree. A BVH update is undefined
// when it changes which triangles are active; a build is not.
bool RefitRebuild() {
    static const bool v = [] {
        const char* env = std::getenv("BB_RT_REFIT_REBUILD");
        const bool on = env && std::atoi(env) != 0;
        if (on) {
            std::printf("RT accel: BB_RT_REFIT_REBUILD=1: refits rebuild the spare copy from "
                        "scratch (no BVH updates)\n");
        }
        return on;
    }();
    return v;
}

// BB_RT_REFIT_UPDATE=1: swaying foliage is refitted with in-place BVH updates, which can hang
// the GPU soon after a load. Otherwise refits write the spare copy (RefitBlas).
bool RefitUpdate() {
    static const bool v = [] {
        const char* env = std::getenv("BB_RT_REFIT_UPDATE");
        const bool on = env && std::atoi(env) != 0;
        if (on) {
            std::printf("RT accel: BB_RT_REFIT_UPDATE=1: swaying foliage BLAS updated in place\n");
        }
        return on;
    }();
    return v;
}

vk::AccelerationStructureGeometryKHR Triangles(u64 vertices, u32 vertex_count, u64 indices) {
    const vk::AccelerationStructureGeometryTrianglesDataKHR triangles{
        .vertexFormat = vk::Format::eR32G32B32Sfloat,
        .vertexData = {.deviceAddress = vertices},
        .vertexStride = BytesPerWorld,
        .maxVertex = vertex_count - 1,
        .indexType = vk::IndexType::eUint32,
        .indexData = {.deviceAddress = indices},
    };
    return {
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles = triangles},
        // No duplicate candidates: light through leaves multiplies per leaf hit.
        .flags = vk::GeometryFlagBitsKHR::eOpaque |
                 vk::GeometryFlagBitsKHR::eNoDuplicateAnyHitInvocation,
    };
}

vk::AccelerationStructureGeometryKHR Instances(u64 address) {
    const vk::AccelerationStructureGeometryInstancesDataKHR instances{
        .arrayOfPointers = VK_FALSE,
        .data = {.deviceAddress = address},
    };
    return {
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances = instances},
    };
}

} // namespace

RtAccel::RtAccel(const Instance& instance_, Scheduler& scheduler_, RtGeometryCache& cache_)
    : instance{instance_}, scheduler{scheduler_}, cache{cache_} {
    if (!cache.Enabled()) {
        return;
    }
    using Usage = vk::BufferUsageFlagBits;
    // RT lamp bounce reads hit triangles' vertices (VK_KHR_ray_tracing_position_fetch).
    if (instance.IsRayPositionFetchSupported()) {
        blas_flags = vk::BuildAccelerationStructureFlagBitsKHR::eAllowDataAccess;
    }
    scratch_alignment =
        std::max<u64>(instance.GetAccelerationStructureProperties()
                          .minAccelerationStructureScratchOffsetAlignment,
                      256);
    const auto device = instance.GetDevice();
    const vk::AccelerationStructureGeometryKHR tlas_geometry = Instances(0);
    const vk::AccelerationStructureBuildGeometryInfoKHR tlas_info{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1,
        .pGeometries = &tlas_geometry,
    };
    const auto tlas_sizes = device.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_info, MaxInstances);
    const auto dynamic_geometry = Triangles(0, RtGeometryCache::DynamicVertices, 0);
    // Updated in place while the same meshes are drawn (BuildDynamic): the flags of a build
    // and its updates must agree.
    dynamic_flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild | blas_flags |
                    (DynamicRefit() ? vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate
                                    : vk::BuildAccelerationStructureFlagsKHR{});
    const vk::AccelerationStructureBuildGeometryInfoKHR dynamic_info{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = dynamic_flags,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1,
        .pGeometries = &dynamic_geometry,
    };
    const auto dynamic_sizes = device.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, dynamic_info,
        RtGeometryCache::DynamicIndices / 3);
    const auto held_geometry = Triangles(0, RtGeometryCache::HeldVertices, 0);
    const vk::AccelerationStructureBuildGeometryInfoKHR held_info{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild | blas_flags,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1,
        .pGeometries = &held_geometry,
    };
    const auto held_sizes = device.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, held_info,
        RtGeometryCache::HeldIndices / 3);

    staging = RtBuffer::Create(instance, StagingBytes, Usage::eAccelerationStructureStorageKHR,
                               RtBuffer::Memory::Device);
    queries = Check(device.createQueryPoolUnique({
        .queryType = vk::QueryType::eAccelerationStructureCompactedSizeKHR,
        .queryCount = QueryCount,
    }));
    scratch = RtBuffer::Create(instance, ScratchBytes, {}, RtBuffer::Memory::Device);
    tlas_buffer = RtBuffer::Create(instance, tlas_sizes.accelerationStructureSize,
                                   Usage::eAccelerationStructureStorageKHR,
                                   RtBuffer::Memory::Device);
    tlas_scratch = RtBuffer::Create(instance, tlas_sizes.buildScratchSize + scratch_alignment, {},
                                    RtBuffer::Memory::Device);
    instances = RtBuffer::Create(
        instance, vk::DeviceSize(InstanceSlots) * MaxInstances * sizeof(VkAccelerationStructureInstanceKHR),
        Usage::eAccelerationStructureBuildInputReadOnlyKHR, RtBuffer::Memory::Upload);
    if (!staging || !scratch || !tlas_buffer || !tlas_scratch || !instances) {
        std::printf("RT accel: buffer creation failed, off\n");
        return;
    }
    tlas = Check(device.createAccelerationStructureKHRUnique({
        .buffer = tlas_buffer->buffer,
        .size = tlas_sizes.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
    }));
    tlas_address = device.getAccelerationStructureAddressKHR({.accelerationStructure = *tlas});
    dynamic_buffer = RtBuffer::Create(instance, dynamic_sizes.accelerationStructureSize,
                                      Usage::eAccelerationStructureStorageKHR,
                                      RtBuffer::Memory::Device);
    dynamic_scratch = RtBuffer::Create(
        instance,
        std::max(dynamic_sizes.buildScratchSize, dynamic_sizes.updateScratchSize) +
            scratch_alignment,
        {}, RtBuffer::Memory::Device);
    refit_scratch = RtBuffer::Create(instance, RefitScratchBytes, {}, RtBuffer::Memory::Device);
    {
        // Sized for the frame's triangle budget (DynamicAlphaIndices / 3) however it falls
        // across the parts: the larger of one part taking it all and an even split. A part is
        // capped at DynamicAlphaTriangles.
        constexpr u32 parts = RtGeometryCache::DynamicAlphaDraws;
        constexpr u32 triangles = RtGeometryCache::DynamicAlphaIndices / 3;
        std::vector<vk::AccelerationStructureGeometryKHR> geometries(
            parts, Triangles(0, RtGeometryCache::DynamicAlphaVertices, 0));
        for (auto& geometry : geometries) {
            geometry.flags = vk::GeometryFlagBitsKHR::eNoDuplicateAnyHitInvocation;
        }
        const vk::AccelerationStructureBuildGeometryInfoKHR info{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild | blas_flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = parts,
            .pGeometries = geometries.data(),
        };
        std::vector<u32> one_large(parts, 1u);
        one_large[0] = std::min(triangles, RtGeometryCache::DynamicAlphaTriangles);
        const std::vector<u32> even(parts, triangles / parts);
        const auto size_for = [&](const std::vector<u32>& counts) {
            return device.getAccelerationStructureBuildSizesKHR(
                vk::AccelerationStructureBuildTypeKHR::eDevice, info, counts);
        };
        const auto large_sizes = size_for(one_large), even_sizes = size_for(even);
        const vk::AccelerationStructureBuildSizesInfoKHR sizes{
            .accelerationStructureSize = std::max(large_sizes.accelerationStructureSize,
                                                  even_sizes.accelerationStructureSize),
            .updateScratchSize =
                std::max(large_sizes.updateScratchSize, even_sizes.updateScratchSize),
            .buildScratchSize = std::max(large_sizes.buildScratchSize, even_sizes.buildScratchSize),
        };
        dynamic_alpha_buffer = RtBuffer::Create(instance, sizes.accelerationStructureSize,
                                                Usage::eAccelerationStructureStorageKHR,
                                                RtBuffer::Memory::Device);
        dynamic_alpha_scratch = RtBuffer::Create(
            instance, sizes.buildScratchSize + scratch_alignment, {}, RtBuffer::Memory::Device);
        if (dynamic_alpha_buffer && dynamic_alpha_scratch) {
            dynamic_alpha_blas = Check(device.createAccelerationStructureKHRUnique({
                .buffer = dynamic_alpha_buffer->buffer,
                .size = sizes.accelerationStructureSize,
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            }));
            dynamic_alpha_address = device.getAccelerationStructureAddressKHR(
                {.accelerationStructure = *dynamic_alpha_blas});
        }
    }
    if (dynamic_buffer && dynamic_scratch) {
        dynamic_blas = Check(device.createAccelerationStructureKHRUnique({
            .buffer = dynamic_buffer->buffer,
            .size = dynamic_sizes.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
        dynamic_address =
            device.getAccelerationStructureAddressKHR({.accelerationStructure = *dynamic_blas});
    } else {
        std::printf("RT accel: dynamic BLAS buffers failed, animated meshes are not traced\n");
    }
    // Held dynamics (culled animated meshes at their last pose): own BLAS and scratch, built
    // alongside the dynamic one.
    held_buffer = RtBuffer::Create(instance, held_sizes.accelerationStructureSize,
                                   Usage::eAccelerationStructureStorageKHR,
                                   RtBuffer::Memory::Device);
    held_scratch = RtBuffer::Create(instance, held_sizes.buildScratchSize + scratch_alignment, {},
                                    RtBuffer::Memory::Device);
    if (held_buffer && held_scratch) {
        held_blas = Check(device.createAccelerationStructureKHRUnique({
            .buffer = held_buffer->buffer,
            .size = held_sizes.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
        held_address =
            device.getAccelerationStructureAddressKHR({.accelerationStructure = *held_blas});
    } else {
        std::printf("RT accel: held BLAS buffers failed, culled animated meshes are not traced\n");
    }
    enabled = true;
    // Merged static BLAS: BB_RT_NO_MERGE=1 keeps every entry its own instance (the A/B);
    // BB_RT_MERGE_CELL=<metres> sets the cell size.
    {
        const char* env = std::getenv("BB_RT_NO_MERGE");
        merge_enabled = !(env && std::atoi(env) != 0);
        if (const char* metres = std::getenv("BB_RT_MERGE_CELL")) {
            cell_metres = std::clamp(float(std::atof(metres)), 8.0f, 1024.0f);
        }
        raster_table = RtBuffer::Create(instance, vk::DeviceSize(MaxInstances) * 4, {},
                                        RtBuffer::Memory::Upload);
        if (raster_table) {
            std::memset(raster_table->mapped, 0, size_t(MaxInstances) * 4);
        }
        if (merge_enabled) {
            merge_queries = Check(device.createQueryPoolUnique({
                .queryType = vk::QueryType::eAccelerationStructureCompactedSizeKHR,
                .queryCount = MergeQueries,
            }));
            const auto& props = instance.GetAccelerationStructureProperties();
            if (props.maxGeometryCount < MaxInstances) {
                std::printf("RT accel: merged BLAS off: %llu geometries a BLAS at most\n",
                            (unsigned long long)props.maxGeometryCount);
                merge_enabled = false;
            }
        }
        std::printf("RT accel: merged static BLAS %s (cells of %.0f m)\n",
                    merge_enabled ? "on" : "off (BB_RT_NO_MERGE=1)", cell_metres);
    }
    RtBreadcrumbs::describe_ray = [this](const float* o, const float* d, float t) {
        DescribeRay(o, d, t);
    };
    RtBreadcrumbs::describe_refits = [this] { DescribeRefits(); };
    std::printf("RT accel: on (BLAS staging %llu MiB, compacted into %llu MiB chunks; TLAS %llu "
                "KiB for %u instances)\n",
                (unsigned long long)(StagingBytes >> 20), (unsigned long long)(ChunkBytes >> 20),
                (unsigned long long)(tlas_sizes.accelerationStructureSize >> 10), MaxInstances);
    if (NoRefit()) {
        std::printf("RT accel: BB_RT_NO_REFIT=1: swaying foliage BLAS are not updated\n");
    }
}

RtAccel::~RtAccel() {
    if (enabled) {
        scheduler.Finish();
    }
}

u64 RtAccel::RasterTableAddress() const noexcept {
    return raster_table ? raster_table->address : 0;
}

void RtAccel::Reset() {
    // RtGeometryCache::Drop waited for the GPU before it changed the generation.
    blas.clear();
    staged.clear();
    built_serial.clear();
    staging_head = 0;
    retired.clear(); // before the chunks they point into
    retired_buffers.clear();
    cells.clear();
    cell_index.clear();
    merge.clear();
#ifndef BB_PT_PUBLIC
    merge_foliage_cells_live = false;
#endif
    chunks.clear();
    position_chunks.clear();
    positions_bytes = merged_bytes = 0;
    compacted_bytes = compacted_from = 0;
    updatable_bytes = updatable_triangles = 0;
    staging_full_logged = false;
    built_triangles = 0;
    tlas_instances = 0;
    replaced_tree_entries.clear();
    ++tlas_generation;
    report_blas = 0;
    dynamic_live = false;
    dynamic_alpha_live = false;
    held_live = false;
    held_triangles = 0;
    marked_hidden.clear();
    marked_glass.clear();
    marked_tinted_panes.clear();
    glass_changed = false;
#ifndef BB_PT_PUBLIC
    glass_coverage.Clear();
    marked_glass_indices.clear();
    glass_merged_cells.clear();
#endif
}

bool RtAccel::UpdateHidden(const RtMeshMarks* marks) {
    hidden_snapshot.clear();
    if (marks && marks->HasHidden()) {
        // Check the compact bit table before checking the more expensive slot identity.
        const auto& more = marks->EntryMore();
        const auto count = std::min(cache.Entries().size(), more.size());
        for (u32 i = 0; i < count; ++i) {
            if ((more[i] & (RtMeshMarks::Hidden >> RtMeshMarks::MoreShift)) && marks->IsHidden(i)) {
                hidden_snapshot.push_back(i);
            }
        }
    }
    if (hidden_snapshot == marked_hidden) {
        return false;
    }
    hidden_snapshot.swap(marked_hidden);

    // Retire a cell immediately when it contains a hidden mesh. Its visible members
    // trace through their per-entry BLAS until the usual merge budget rebuilds the cell.
    for (const u32 i : marked_hidden) {
        if (i < merge.size() && merge[i].live) {
            RetireMergedBlas(cells[merge[i].cell]);
        }
    }
    return true;
}

bool RtAccel::IsMarkedHidden(u32 entry) const {
    return !marked_hidden.empty() && std::ranges::binary_search(marked_hidden, entry);
}

void RtAccel::OnFrameStart(const RtMeshMarks* marks) {
    if (!enabled) {
        return;
    }
    ++frame;
    NoteHitch();
    auto& work = recent_work[frame % recent_work.size()];
    work = {};
    if (cache.Generation() != cache_generation) {
        if (!blas.empty()) {
            std::printf("RT accel: dropped %zu BLAS (cache generation)\n", blas.size());
        }
        cache_generation = cache.Generation();
        Reset();
    }
    FreeRetired();
    const bool retired_now = RetireEvicted();
    const size_t before = blas.size();
    const u64 compacted_before = compacted_bytes;
    Compact();
    const u64 built_before = built_triangles;
    const bool rebuilt_now = BuildBlas();
    work.blas_triangles = built_triangles - built_before;
    const bool hidden_changed = UpdateHidden(marks);
#ifndef BB_PT_PUBLIC
    const auto& settings = BbSettings::Get();
    const bool foliage_requested = merge_enabled && dynamic_blas && raster_table &&
                                   cache.Active() && settings.rt_path && !NoRefit() &&
                                   settings.rt_debug_merge_foliage.load(std::memory_order_relaxed);
    const bool foliage_toggled = foliage_requested != merge_foliage;
    merge_foliage = foliage_requested;
    const bool foliage_retired = RetireStaleFoliage(marks, true);
#else
    constexpr bool foliage_retired = false;
#endif
    const bool merged_now = MergeFrame(marks);
    if (blas.size() != before || rebuilt_now || cache.DynamicVersion() != dynamic_version ||
        compacted_bytes != compacted_before || glass_changed || retired_now || merged_now ||
        hidden_changed || foliage_retired) {
        glass_changed = false;
        dynamic_version = cache.DynamicVersion();
        BuildTlas();
        work.tlas = true;
    }
    Report();
    ReportMerged();
#ifndef BB_PT_PUBLIC
    if (foliage_toggled || (merge_foliage && frame % 120 == 0)) {
        ReportFoliageMerge();
    }
#endif
}

// A frame start more than HitchMs after the previous one logs what the last frames built. A
// frame's GPU work shows up on the CPU a frame or two later, at the scheduler's waits.
void RtAccel::NoteHitch() {
    constexpr double HitchMs = 50.0;
    constexpr u32 MaxLogged = 1000;
    const double now = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    const double took = last_frame_start > 0.0 ? now - last_frame_start : 0.0;
    last_frame_start = now;
    if (took > 0.0 && took < HitchMs) {
        typical_ms = typical_ms > 0.0 ? typical_ms + (took - typical_ms) / 64.0 : took;
    }
    if (took < HitchMs || frame < 600 || hitches_logged >= MaxLogged) {
        return; // loading frames are long anyway
    }
    ++hitches_logged;
    std::string built;
    for (u64 back = 1; back <= recent_work.size() - 1 && back < frame; ++back) {
        const auto& w = recent_work[(frame - back) % recent_work.size()];
        built += fmt::format("; -{}: BLAS {} tris", back, w.blas_triangles);
        if (w.merged_cell >= 0) {
            built += fmt::format(", merged cell {} ({} tris, {})", w.merged_cell,
                                 w.merged_triangles, w.merged_removal ? "removal" : "additions");
        }
        if (w.tlas) {
            built += ", TLAS";
        }
    }
    std::printf("RT hitch: frame %llu (GPU frame %llu) started %.0f ms after the last (typical "
                "%.0f ms)%s\n",
                (unsigned long long)frame,
                (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed), took,
                typical_ms, built.c_str());
    BbSampler::NoteHitch(frame, took);
}

bool RtAccel::BuildBlas() {
    const auto entries = cache.Entries();
    const auto device = instance.GetDevice();
    struct Job {
        u64 vertices, indices, scratch;
        u32 vertex_count, triangles;
        vk::AccelerationStructureKHR dst;
        vk::BuildAccelerationStructureFlagsKHR flags;
        u32 query;
        u32 entry, serial; ///< the cache entry (its ring item frees once the build is done)
        /// Merged static BLAS: the entry's world positions copied out of the cache's ring
        /// (reused once this build is done) into position storage (copy_size 0: none).
        vk::Buffer copy_src, copy_dst;
        u64 copy_src_offset = 0, copy_dst_offset = 0, copy_size = 0;
    };
    std::vector<Job> jobs;
    u64 scratch_used = 0, triangles = 0;
    const vk::Buffer world_buffer = cache.WorldBuffer();
    // Queues entry `index`'s build into blas[index] (an existing, empty slot). 1: queued;
    // 0: skipped for good (the slot stays empty, never traced); -1: no room this frame
    // (budgets, staging, compactions), try again next frame.
    const auto queue = [&](u32 index) -> int {
        const auto& entry = entries[index];
        const u32 count = entry.indices / 3;
        const u64 vertices = cache.VertexAddress() + entry.vertex_offset * BytesPerWorld;
        const u64 indices = cache.IndexAddress() + entry.index_offset * 4;
        const auto geometry = Triangles(vertices, entry.vertices, indices);
        // Swaying foliage and moving objects' parts (doors) are refitted every frame near the
        // camera (RtGeometryCache::Refits). Those BLAS are built in their final place and never
        // compacted: updating a compacted BLAS in place can hang the GPU in traversal
        // (docs/RT_SHADOWS.md, "GPU hang on load").
        const bool updatable = (entry.alpha || entry.movable) && refit_scratch;
        const auto flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                           blas_flags |
                           (updatable ? vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate
                                      : vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction);
        const vk::AccelerationStructureBuildGeometryInfoKHR info{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = 1,
            .pGeometries = &geometry,
        };
        const auto sizes = device.getAccelerationStructureBuildSizesKHR(
            vk::AccelerationStructureBuildTypeKHR::eDevice, info, count);
        const u64 scratch_offset = AlignUp(scratch_used, scratch_alignment);
        if (scratch_offset + sizes.buildScratchSize > ScratchBytes) {
            if (jobs.empty()) {
                std::printf("RT accel: entry %u needs %llu MiB of build scratch, skipped\n",
                            index, (unsigned long long)(sizes.buildScratchSize >> 20));
                return 0; // never traced
            }
            return -1; // next frame
        }
        if (raster_table && index < MaxInstances) {
            static_cast<u32*>(raster_table->mapped)[index] = entry.raster;
        }
        if (updatable) {
            const auto place = AllocateCompacted(sizes.accelerationStructureSize);
            if (!place) {
                return -1; // out of memory: try again later
            }
            Blas built;
            built.handle = Check(device.createAccelerationStructureKHRUnique({
                .buffer = place->buffer,
                .offset = place->offset,
                .size = sizes.accelerationStructureSize,
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            }));
            built.address = device.getAccelerationStructureAddressKHR(
                {.accelerationStructure = *built.handle});
            built.update_scratch = std::max<u64>(sizes.updateScratchSize, 1);
            built.build_scratch = std::max<u64>(sizes.buildScratchSize, 1);
            built.flags = flags;
            built.storage = place->chunk;
            built.storage_offset = place->offset;
            built.storage_size = place->size;
            // The ping-pong copy for refit rebuilds (RefitBlas); without one (out of memory)
            // the refit rebuilds in place.
            if (const auto spare = AllocateCompacted(sizes.accelerationStructureSize)) {
                built.spare_handle = Check(device.createAccelerationStructureKHRUnique({
                    .buffer = spare->buffer,
                    .offset = spare->offset,
                    .size = sizes.accelerationStructureSize,
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                }));
                built.spare_address = device.getAccelerationStructureAddressKHR(
                    {.accelerationStructure = *built.spare_handle});
                built.spare_storage = spare->chunk;
                built.spare_offset = spare->offset;
                built.spare_size = spare->size;
                updatable_bytes += sizes.accelerationStructureSize;
            }
            jobs.push_back({vertices, indices, scratch->address + scratch_offset, entry.vertices,
                            count, *built.handle, flags, NoQuery, index, entry.serial});
            blas[index] = std::move(built);
#ifndef BB_PT_PUBLIC
            blas[index].foliage_build_frame = frame;
#endif
            built_serial[index] = entry.serial;
            updatable_bytes += sizes.accelerationStructureSize;
            updatable_triangles += count;
            scratch_used = scratch_offset + sizes.buildScratchSize;
            triangles += count;
            built_triangles += count;
            return 1;
        }
        if (staged.size() >= QueryCount) {
            return -1; // compactions pending
        }
        const auto offset = AllocateStaging(sizes.accelerationStructureSize);
        if (!offset) {
            if (!staging_full_logged && staged.empty()) {
                std::printf("RT accel: entry %u needs %llu MiB, more than the staging ring, "
                            "skipped\n",
                            index, (unsigned long long)(sizes.accelerationStructureSize >> 20));
                return 0; // never traced
            }
            return -1; // staging in use: next frame
        }
        Blas built;
        built.handle = Check(device.createAccelerationStructureKHRUnique({
            .buffer = staging->buffer,
            .offset = *offset,
            .size = sizes.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
        built.address = device.getAccelerationStructureAddressKHR(
            {.accelerationStructure = *built.handle});
        built.flags = flags;
        const u32 query = next_query++ % QueryCount;
        Job job{vertices, indices, scratch->address + scratch_offset, entry.vertices,
                count, *built.handle, flags, query, index, entry.serial};
        // Opaque static entries may be merged later (MergeFrame): keep their positions.
        if (merge_enabled && !entry.alpha_tested && world_buffer && !entry.ForwardPane()) {
            if (const auto place = AllocatePositions(u64(entry.vertices) * BytesPerWorld)) {
                if (merge.size() <= index) {
                    merge.resize(index + 1);
                }
                auto& m = merge[index];
                m.positions = place->chunk;
                m.positions_offset = place->offset;
                m.positions_size = place->size;
                job.copy_src = world_buffer;
                job.copy_src_offset = entry.vertex_offset * BytesPerWorld;
                job.copy_dst = place->buffer;
                job.copy_dst_offset = place->offset;
                job.copy_size = u64(entry.vertices) * BytesPerWorld;
            }
        }
        jobs.push_back(job);
        staged.push_back({index, *offset, sizes.accelerationStructureSize, query,
                          scheduler.CurrentTick()});
        blas[index] = std::move(built);
#ifndef BB_PT_PUBLIC
        blas[index].foliage_build_frame = frame;
#endif
        built_serial[index] = entry.serial;
        compacted_from += sizes.accelerationStructureSize;
        scratch_used = scratch_offset + sizes.buildScratchSize;
        triangles += count;
        built_triangles += count;
        return 1;
    };
    // New entries build in admission order.
    while (blas.size() < entries.size() && jobs.size() < BuildsPerFrame &&
           triangles < TrianglesPerFrame) {
        const auto& entry = entries[blas.size()];
        if (!entry.ready) {
            break;
        }
        const u32 index = u32(blas.size());
        blas.emplace_back();
        built_serial.push_back(entry.serial);
        if (entry.evicted) {
            continue; // evicted before its build: never traced
        }
        const int queued = queue(index);
        if (queued < 0) {
            blas.pop_back(); // no room this frame: the append cursor stays here
            built_serial.pop_back();
            break;
        }
        if (queued == 0) {
            cache.NoteNeverBuilt(index, entry.serial); // its ring item frees now
        }
    }
    // Reused slots (Entry::serial changed) build again once the old BLAS is retired
    // (RetireEvicted) and the new capture is ready; the slot's stale state starts over.
    bool rebuilt = false;
    for (u32 i = 0; i < blas.size() && i < entries.size(); ++i) {
        if (jobs.size() >= BuildsPerFrame || triangles >= TrianglesPerFrame) {
            break;
        }
        const auto& entry = entries[i];
        if (built_serial[i] == entry.serial || entry.evicted || !entry.ready) {
            continue;
        }
        if (blas[i].address || blas[i].spare_address ||
            std::ranges::any_of(staged, [i](const Staged& s) { return s.blas == i; })) {
            continue; // the old BLAS retires first (RetireEvicted, Compact)
        }
        if (i < marked_glass.size() && marked_glass[i]) {
            marked_glass[i] = 0; // the old entry's mark
            glass_changed = true;
        }
        if (i < marked_tinted_panes.size() && marked_tinted_panes[i]) {
            marked_tinted_panes[i] = 0;
            glass_changed = true;
        }
        if (i < merge.size()) {
            merge[i].flips = 0; // its cell starts over in MergeFrame (the serial changed)
        }
        const int queued = queue(i);
        if (queued < 0) {
            break;
        }
        if (queued == 0) {
            built_serial[i] = entry.serial; // skipped for good: not rescanned
            cache.NoteNeverBuilt(i, entry.serial);
        } else {
            rebuilt = true;
        }
    }
    if (jobs.empty()) {
        return rebuilt;
    }
    const u64 note_tick = scheduler.CurrentTick();
    for (const auto& job : jobs) {
        // The build reads the entry's ring positions: the item frees once this tick is done.
        cache.NoteBuildRecorded(job.entry, job.serial, note_tick);
    }
    const RtProfileScope profile{"RT BLAS builds"};
    scheduler.EndRendering();
    scheduler.Record([jobs = std::move(jobs), pool = *queries](vk::CommandBuffer cmd) {
        // The shared scratch buffer was used by the previous batch.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        // The positions kept for merged BLAS (read by merged builds in later frames, after
        // their own barrier); the conversion wrote the ring before this frame's builds.
        bool copied = false;
        for (const auto& job : jobs) {
            if (job.copy_size) {
                cmd.copyBuffer(job.copy_src, job.copy_dst,
                               vk::BufferCopy{job.copy_src_offset, job.copy_dst_offset,
                                              job.copy_size});
                copied = true;
            }
        }
        if (copied) {
            const vk::MemoryBarrier2 kept{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &kept});
        }
        std::vector<vk::AccelerationStructureGeometryKHR> geometries;
        std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<vk::AccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> range_ptrs;
        geometries.reserve(jobs.size());
        infos.reserve(jobs.size());
        ranges.reserve(jobs.size());
        for (const auto& job : jobs) {
            geometries.push_back(Triangles(job.vertices, job.vertex_count, job.indices));
            infos.push_back({
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                .flags = job.flags,
                .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                .dstAccelerationStructure = job.dst,
                .geometryCount = 1,
                .pGeometries = &geometries.back(),
                .scratchData = {.deviceAddress = job.scratch},
            });
            ranges.push_back({.primitiveCount = job.triangles});
            range_ptrs.push_back(&ranges.back());
        }
        for (const auto& job : jobs) {
            if (job.query != NoQuery) {
                cmd.resetQueryPool(pool, job.query, 1);
            }
        }
        cmd.buildAccelerationStructuresKHR(infos, range_ptrs);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        // Compacted sizes, read back once this submission is done (Compact).
        for (const auto& job : jobs) {
            if (job.query == NoQuery) {
                continue; // updatable: not compacted
            }
            cmd.writeAccelerationStructuresPropertiesKHR(
                job.dst, vk::QueryType::eAccelerationStructureCompactedSizeKHR, pool, job.query);
        }
    });
    return rebuilt;
}

// Ring order: entries are built and compacted in order, so space is freed from the oldest.
std::optional<u64> RtAccel::AllocateStaging(u64 size) {
    size = AlignUp(size, 256);
    if (staged.empty()) {
        staging_head = 0;
    }
    const u64 tail = staged.empty() ? 0 : staged.front().offset;
    u64 offset;
    if (staged.empty() || staging_head > tail) {
        if (staging_head + size <= StagingBytes) {
            offset = staging_head;
        } else if (size < tail) {
            offset = 0;
        } else {
            return std::nullopt;
        }
    } else if (staging_head < tail && staging_head + size < tail) {
        offset = staging_head;
    } else {
        return std::nullopt; // full (head == tail with entries in flight)
    }
    if (offset + size > StagingBytes) {
        return std::nullopt;
    }
    staging_head = offset + size;
    return offset;
}

// Compacted BLAS live in ChunkBytes buffers (one of their own when larger), added as needed;
// evicted BLAS' space is reused (per-chunk free lists; sizes stay 256-aligned).
std::optional<RtAccel::CompactedPlace> RtAccel::AllocateCompacted(u64 size) {
    size = AlignUp(size, 256);
    for (auto& chunk : chunks) {
        if (const auto offset = chunk->space.Allocate(size)) {
            return CompactedPlace{chunk->buffer->buffer, *offset, chunk.get(), size};
        }
    }
    const u64 bytes = std::max(size, ChunkBytes);
    auto buffer = RtBuffer::Create(instance, bytes,
                                   vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR,
                                   RtBuffer::Memory::Device);
    if (!buffer) {
        return std::nullopt;
    }
    chunks.push_back(
        std::make_unique<Chunk>(Chunk{std::move(buffer), Rt::RangeAllocator{bytes}}));
    auto& chunk = *chunks.back();
    const u64 offset = *chunk.space.Allocate(size);
    return CompactedPlace{chunk.buffer->buffer, offset, &chunk, size};
}

// Entries the cache evicted, or whose slot was reused (Entry::serial changed). Their BLAS
// leave the TLAS now (addresses cleared); the handles and chunk space wait in `retired` until
// no frame in flight can reference them (FreeRetired).
bool RtAccel::RetireEvicted() {
    const auto entries = cache.Entries();
    bool any = false;
    for (u32 i = 0; i < blas.size() && i < entries.size(); ++i) {
        auto& b = blas[i];
        const bool stale = entries[i].evicted || built_serial[i] != entries[i].serial;
        if (!stale || (!b.address && !b.spare_address)) {
            continue;
        }
        // Still staged (built, compaction pending): its staging slot owns it until then.
        if (std::ranges::any_of(staged, [i](const Staged& s) { return s.blas == i; })) {
            continue;
        }
        const u64 tick = scheduler.CurrentTick();
        if (b.address) {
            retired.push_back({std::move(b.handle), b.storage, b.storage_offset, b.storage_size,
                               tick});
            if (b.flags & vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate) {
                updatable_bytes -= std::min(updatable_bytes, b.storage_size);
            } else {
                compacted_bytes -= std::min(compacted_bytes, b.storage_size);
            }
        }
        if (b.spare_address) {
            retired.push_back({std::move(b.spare_handle), b.spare_storage, b.spare_offset,
                               b.spare_size, tick});
            updatable_bytes -= std::min(updatable_bytes, b.spare_size);
        }
        b.address = b.spare_address = 0;
        b.storage = b.spare_storage = nullptr;
        // Its kept positions: a merged build in flight may still read them.
        if (i < merge.size() && merge[i].positions) {
            auto& m = merge[i];
            retired.push_back({{}, m.positions, m.positions_offset, m.positions_size, tick});
            positions_bytes -= std::min(positions_bytes, m.positions_size);
            m.positions = nullptr;
            m.positions_offset = m.positions_size = 0;
        }
        ++retired_count;
        any = true;
    }
    return any;
}

void RtAccel::FreeRetired() {
    while (!retired.empty() && scheduler.IsFree(retired.front().tick)) {
        const auto& item = retired.front();
        if (item.chunk) {
            item.chunk->space.Free(item.offset, item.size);
        }
        retired.pop_front(); // the handle is destroyed here
    }
    while (!retired_buffers.empty() && scheduler.IsFree(retired_buffers.front().second)) {
        retired_buffers.pop_front();
    }
}

// Frame start: BLAS whose build is done move into compacted storage (one copy each); staging
// space of copies that are done is freed. The TLAS is rebuilt by the caller (new addresses).
void RtAccel::Compact() {
    const auto device = instance.GetDevice();
    struct Copy {
        vk::AccelerationStructureKHR src, dst;
        bool compact;
    };
    std::vector<Copy> copies;
    for (auto& item : staged) {
        if (item.copy_tick || !scheduler.IsFree(item.tick)) {
            if (!item.copy_tick) {
                break; // later builds are not done either
            }
            continue;
        }
        u64 size = 0;
        const auto result = device.getQueryPoolResults(
            *queries, item.query, 1, sizeof(size), &size, sizeof(size),
            vk::QueryResultFlagBits::e64);
        auto& target = blas[item.blas];
        // Without a size (query failed) a plain copy still frees the staging space.
        const bool compact = result == vk::Result::eSuccess && size > 0 && size <= item.size;
        if (!compact) {
            size = item.size;
        }
        const auto place = AllocateCompacted(size);
        if (!place) {
            break; // out of memory: try again later
        }
        auto compacted = Check(device.createAccelerationStructureKHRUnique({
            .buffer = place->buffer,
            .offset = place->offset,
            .size = size,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
        copies.push_back({*target.handle, *compacted, compact});
        item.old = std::move(target.handle);
        target.handle = std::move(compacted);
        target.storage = place->chunk;
        target.storage_offset = place->offset;
        target.storage_size = place->size;
        target.address =
            device.getAccelerationStructureAddressKHR({.accelerationStructure = *target.handle});
        compacted_bytes += size;
        item.copy_tick = scheduler.CurrentTick();
    }
    if (!copies.empty()) {
        const RtProfileScope profile{"RT BLAS compaction"};
        scheduler.EndRendering();
        scheduler.Record([copies = std::move(copies)](vk::CommandBuffer cmd) {
            // Builds and refits wrote the sources.
            const vk::MemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                 vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
            for (const auto& copy : copies) {
                cmd.copyAccelerationStructureKHR({
                    .src = copy.src,
                    .dst = copy.dst,
                    .mode = copy.compact ? vk::CopyAccelerationStructureModeKHR::eCompact
                                         : vk::CopyAccelerationStructureModeKHR::eClone,
                });
            }
            const vk::MemoryBarrier2 after{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        });
    }
    // The copy is done, and so is every earlier frame's use of the staging BLAS.
    while (!staged.empty() && staged.front().copy_tick &&
           scheduler.IsFree(staged.front().copy_tick)) {
        staged.pop_front();
    }
}

void RtAccel::BuildDynamic(const RtDynamicGeometry& geometry) {
    if (!enabled || !dynamic_blas) {
        return;
    }
#ifndef BB_PT_PUBLIC
    // A skipped refit still writes the cache positions, so retire the group before tracing.
    const auto entries = cache.Entries();
    for (const u32 i : cache.Refits()) {
        if (i < blas.size() && i < entries.size() && built_serial[i] == entries[i].serial) {
            blas[i].foliage_write_frame = frame;
        }
    }
    const bool foliage_retired = RetireStaleFoliage(nullptr, false);
#else
    constexpr bool foliage_retired = false;
#endif
    const bool drawn = geometry.index_count >= 3 && geometry.vertex_count > 0;
    const bool refits = !NoRefit() && !cache.Refits().empty();
    if (refits) {
        RefitBlas();
    }
    const bool alpha_drawn = geometry.alpha_count > 0 && dynamic_alpha_blas;
    if (alpha_drawn) {
        BuildDynamicAlpha(geometry);
    }
    const bool held = geometry.held_index_count >= 3 && held_blas;
    if (!drawn && !dynamic_live && !refits && !alpha_drawn && !dynamic_alpha_live && !held &&
        !held_live) {
        // Nothing animated, but an entry's flags may have changed since the frame-start
        // build (CachePolicy::Seen clears `gone` on the draw): the TLAS follows them now.
        if (foliage_retired || cache.DynamicVersion() != dynamic_version) {
            dynamic_version = cache.DynamicVersion();
            BuildTlas();
        }
        return;
    }
    dynamic_alpha_live = alpha_drawn;
    // `update`: the BLAS as it is, moved to the new positions in place (the same index
    // values, counts and flags as its last build).
    const auto record_build = [this](u64 vertices, u32 vertex_count, u64 indices, u32 index_count,
                                     vk::AccelerationStructureKHR dst, u64 scratch,
                                     const char* what,
                                     vk::BuildAccelerationStructureFlagsKHR flags, bool update) {
        const u64 scratch_address = AlignUp(scratch, scratch_alignment);
        const RtProfileScope profile{what};
        scheduler.EndRendering();
        scheduler.Record([vertices, vertex_count, indices, index_count, scratch_address, dst,
                          flags, update](vk::CommandBuffer cmd) {
            // Earlier ray queries read the BLAS being rebuilt; the conversion's own barrier
            // orders the world positions before this build.
            const vk::MemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
            const auto triangles = Triangles(vertices, vertex_count, indices);
            const vk::AccelerationStructureBuildGeometryInfoKHR info{
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                .flags = flags,
                .mode = update ? vk::BuildAccelerationStructureModeKHR::eUpdate
                               : vk::BuildAccelerationStructureModeKHR::eBuild,
                .srcAccelerationStructure = update ? dst : vk::AccelerationStructureKHR{},
                .dstAccelerationStructure = dst,
                .geometryCount = 1,
                .pGeometries = &triangles,
                .scratchData = {.deviceAddress = scratch_address},
            };
            const vk::AccelerationStructureBuildRangeInfoKHR range{
                .primitiveCount = index_count / 3};
            const vk::AccelerationStructureBuildRangeInfoKHR* range_ptr = &range;
            cmd.buildAccelerationStructuresKHR(info, range_ptr);
            const vk::MemoryBarrier2 after{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        });
    };
    if (drawn) {
        // The same meshes as the BLAS holds (every index value last frame's, no triangle
        // turned on or off: Vulkan's conditions for an update; the cache sees to both).
        const bool update = DynamicRefit() && geometry.update && dynamic_live &&
                            geometry.vertex_count == dynamic_built_vertices &&
                            geometry.index_count == dynamic_built_indices;
        record_build(geometry.vertices, geometry.vertex_count, geometry.indices,
                     geometry.index_count, *dynamic_blas, dynamic_scratch->address,
                     update ? "RT dynamic BLAS (update)" : "RT dynamic BLAS", dynamic_flags,
                     update);
        dynamic_built_vertices = geometry.vertex_count;
        dynamic_built_indices = geometry.index_count;
    }
    if (held) {
        // Culled animated meshes at their last pose (the cache's held arena).
        record_build(geometry.held_vertices, RtGeometryCache::HeldVertices, geometry.held_indices,
                     geometry.held_index_count, *held_blas, held_scratch->address, "RT held BLAS",
                     vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild | blas_flags,
                     false);
    }
    dynamic_live = drawn;
    dynamic_triangles = drawn ? geometry.index_count / 3 : 0;
    held_live = held;
    held_triangles = held ? geometry.held_index_count / 3 : 0;
    dynamic_version = cache.DynamicVersion();
    BuildTlas();
}

// Hair and capes: one geometry per draw (non-opaque: the rays test their alpha), rebuilt every
// frame they are drawn.
void RtAccel::BuildDynamicAlpha(const RtDynamicGeometry& geometry) {
    dynamic_alpha_custom = geometry.alpha_custom_index;
    const u64 scratch_address = AlignUp(dynamic_alpha_scratch->address, scratch_alignment);
    const RtProfileScope profile{"RT dynamic alpha BLAS"};
    scheduler.EndRendering();
    scheduler.Record([geometry, scratch_address, blas_flags = blas_flags,
                      dst = *dynamic_alpha_blas](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        std::array<vk::AccelerationStructureGeometryKHR, RtGeometryCache::DynamicAlphaDraws>
            geometries{};
        std::array<vk::AccelerationStructureBuildRangeInfoKHR, RtGeometryCache::DynamicAlphaDraws>
            ranges{};
        for (u32 i = 0; i < geometry.alpha_count; ++i) {
            const auto& part = geometry.alpha_parts[i];
            geometries[i] = Triangles(part.vertices, part.vertex_count, part.indices);
            // Not opaque: candidate hits reach the shader (once each).
            geometries[i].flags = vk::GeometryFlagBitsKHR::eNoDuplicateAnyHitInvocation;
            ranges[i] = {.primitiveCount = part.index_count / 3};
        }
        const vk::AccelerationStructureBuildGeometryInfoKHR info{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild | blas_flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = dst,
            .geometryCount = geometry.alpha_count,
            .pGeometries = geometries.data(),
            .scratchData = {.deviceAddress = scratch_address},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR* range_ptr = ranges.data();
        cmd.buildAccelerationStructuresKHR(info, range_ptr);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
}

// Swaying entries: their world positions were rewritten this frame, so their BLAS are refreshed
// (same triangles, new positions) in one batch while the scratch lasts. With a spare copy: a
// cheap BVH update out of place (reads the last tree, writes the spare) and the copies swap, so
// a tree a frame in flight may traverse is never rewritten. Rewriting in place, by update or
// rebuild, can hang traversal. Without a spare: a full rebuild in the BLAS's place.
void RtAccel::RefitBlas() {
    struct Job {
        u64 vertices, indices, scratch;
        u32 vertex_count, triangles;
        vk::AccelerationStructureKHR src, dst; ///< src: update from it; null: full rebuild
        vk::BuildAccelerationStructureFlagsKHR flags;
    };
    std::vector<Job> jobs;
    u64 scratch_used = 0, triangles = 0;
    const auto entries = cache.Entries();
    // BB_RT_REFIT_UPDATE: in-place updates (diagnostic; they can hang traversal).
    const bool in_place_update = RefitUpdate();
    // BB_RT_REFIT_REBUILD: the out-of-place refits as full builds, no BVH update anywhere.
    const bool rebuild = !in_place_update && RefitRebuild();
    static u32 refused_logged = 0;
    static u32 duplicate_logged = 0;
    for (const u32 i : cache.Refits()) {
        if (i >= blas.size() || !blas[i].address || !blas[i].update_scratch) {
            continue; // not built yet: its build reads the new positions
        }
        // The same BLAS twice in one build command is undefined (the spec forbids src/dst
        // overlap between infos) and can fault the GPU. The cache queues one refit per entry a
        // frame; this is the last line of defence.
        const vk::AccelerationStructureKHR current = *blas[i].handle;
        if (std::ranges::any_of(jobs, [current](const Job& job) {
                return job.dst == current || job.src == current;
            })) {
            if (duplicate_logged < 8) {
                ++duplicate_logged;
                std::printf("RT accel: refit of entry %u twice in a frame, the second skipped: "
                            "%s\n",
                            i, cache.Describe(i).c_str());
            }
            continue;
        }
        const auto& entry = entries[i];
        // An entry a refit must never reach (its ranges may be gone or its BLAS not
        // updatable): skipped and reported.
        const bool updatable =
            bool(blas[i].flags & vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate);
        const bool refusable = entry.evicted || entry.dynamic || !entry.ready ||
                               !entry.bounded || !(entry.alpha || entry.movable) || !updatable;
        if (refusable) {
            if (refused_logged < 8) {
                ++refused_logged;
                std::printf("RT accel: refit of entry %u refused (evicted %d dynamic %d ready %d "
                            "bounded %d alpha %d movable %d updatable %d): %s\n",
                            i, entry.evicted, entry.dynamic, entry.ready, entry.bounded,
                            entry.alpha, entry.movable, updatable, cache.Describe(i).c_str());
            }
            continue;
        }
        // A moving object's part is rebuilt, not updated: a door swung open or a lift ridden up
        // leaves the BVH of its first pose far from its triangles.
        const bool full = rebuild || entry.movable;
        const bool pong = !in_place_update && blas[i].spare_address != 0;
        const bool update = in_place_update || (pong && !full);
        const u64 offset = AlignUp(scratch_used, scratch_alignment);
        const u64 needed = update ? blas[i].update_scratch : blas[i].build_scratch;
        if (offset + needed > RefitScratchBytes) {
            break;
        }
        vk::AccelerationStructureKHR src = in_place_update ? *blas[i].handle
                                                           : vk::AccelerationStructureKHR{};
        if (pong) {
            src = full ? vk::AccelerationStructureKHR{} : *blas[i].handle;
            std::swap(blas[i].handle, blas[i].spare_handle);
            std::swap(blas[i].address, blas[i].spare_address);
        }
        jobs.push_back({cache.VertexAddress() + entry.vertex_offset * BytesPerWorld,
                        cache.IndexAddress() + entry.index_offset * 4,
                        refit_scratch->address + offset, entry.vertices, entry.indices / 3, src,
                        *blas[i].handle, blas[i].flags});
#ifndef BB_PT_PUBLIC
        blas[i].foliage_build_frame = frame;
#endif
        refit_history.push_back({frame, i, entry.indices / 3, entry.vertices,
                                 src ? (pong ? blas[i].spare_address : blas[i].address) : 0,
                                 blas[i].address, refit_scratch->address + offset, bool(src)});
        scratch_used = offset + needed;
        triangles += entry.indices / 3;
    }
    while (refit_history.size() > 512) {
        refit_history.pop_front();
    }
    if (jobs.empty()) {
        return;
    }
    refitted_triangles = triangles;
    const RtProfileScope profile{"RT foliage refit"};
    scheduler.EndRendering();
    scheduler.Record([jobs = std::move(jobs)](vk::CommandBuffer cmd) {
        // Earlier ray queries read these BLAS, their build or last update wrote them (and the
        // shared update scratch); the conversion's barrier orders the positions.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        std::vector<vk::AccelerationStructureGeometryKHR> geometries;
        std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<vk::AccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> range_ptrs;
        geometries.reserve(jobs.size());
        infos.reserve(jobs.size());
        ranges.reserve(jobs.size());
        for (const auto& job : jobs) {
            geometries.push_back(Triangles(job.vertices, job.vertex_count, job.indices));
            // An update must use the flags of the BLAS's build
            // (VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03759); a rebuild keeps them so
            // its size fits the BLAS's place.
            infos.push_back({
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                .flags = job.flags,
                .mode = job.src ? vk::BuildAccelerationStructureModeKHR::eUpdate
                                : vk::BuildAccelerationStructureModeKHR::eBuild,
                .srcAccelerationStructure = job.src,
                .dstAccelerationStructure = job.dst,
                .geometryCount = 1,
                .pGeometries = &geometries.back(),
                .scratchData = {.deviceAddress = job.scratch},
            });
            ranges.push_back({.primitiveCount = job.triangles});
            range_ptrs.push_back(&ranges.back());
        }
        cmd.buildAccelerationStructuresKHR(infos, range_ptrs);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
}

// The device-fault report: the refit batches of the last frames (newest first), each BLAS
// with its entry's description, and the conversion's held-vertex counters.
void RtAccel::DescribeRefits() const {
    const auto held = cache.RefitHeldNow();
    std::printf("GPU fault: refits (frame %llu): %zu recorded, last batch %llu triangles; "
                "held vertices since the start: %u kept from the last frame (not finite), %u "
                "inactive since the build; mode %s\n",
                (unsigned long long)frame, refit_history.size(),
                (unsigned long long)refitted_triangles, held[0], held[1],
                RefitUpdate()    ? "in-place update"
                : RefitRebuild() ? "spare rebuild"
                                 : "spare update");
    u32 printed = 0;
    u64 last_frame = ~0ull;
    u32 frames = 0;
    for (auto it = refit_history.rbegin(); it != refit_history.rend() && printed < 40; ++it) {
        if (it->frame != last_frame) {
            last_frame = it->frame;
            if (++frames > 3) {
                break;
            }
        }
        ++printed;
        std::printf("GPU fault: refit frame %llu entry %u: %u tris, %u vertices, %s src 0x%llx "
                    "dst 0x%llx scratch 0x%llx; %s\n",
                    (unsigned long long)it->frame, it->entry, it->triangles, it->vertices,
                    it->update ? "update" : "build", (unsigned long long)it->src,
                    (unsigned long long)it->dst, (unsigned long long)it->scratch,
                    cache.Describe(it->entry).c_str());
    }
    std::fflush(stdout);
}

void RtAccel::DescribeRay(const float* origin, const float* direction, float t_max) const {
    const auto entries = cache.Entries();
    const auto refits = cache.Refits();
    u32 crossed = 0;
    for (u32 i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!e.bounded) {
            continue;
        }
        float t0 = 0.0f, t1 = t_max;
        for (int k = 0; k < 3 && t0 <= t1; ++k) {
            const float inv = 1.0f / direction[k];
            float a = (e.min[k] - 0.01f - origin[k]) * inv, b = (e.max[k] + 0.01f - origin[k]) * inv;
            if (a > b) {
                std::swap(a, b);
            }
            t0 = std::max(t0, a);
            t1 = std::min(t1, b);
        }
        if (!(t0 <= t1)) {
            continue;
        }
        ++crossed;
        const bool replaced_tree = std::ranges::binary_search(replaced_tree_entries, i);
        const bool in_tlas = !replaced_tree &&
            i < blas.size() && blas[i].address && built_serial[i] == e.serial && !e.evicted &&
            !e.dynamic && !e.hidden && !e.gone && !e.superseded && !e.probation &&
            !IsMarkedHidden(i);
        const bool merged = i < merge.size() && merge[i].live;
        const bool refitted = std::ranges::find(refits, i) != refits.end();
        std::printf("  entry %u at %.2f-%.2f m: vs %08x ps %08x, %u tris, box (%.2f %.2f %.2f)-"
                    "(%.2f %.2f %.2f)%s%s%s%s%s%s, BLAS 0x%llx\n",
                    i, t0, t1, u32(e.key.shader), u32(e.pixel_shader), e.indices / 3, e.min[0],
                    e.min[1], e.min[2], e.max[0], e.max[1], e.max[2],
                    replaced_tree ? ", replaced by a live tree"
                    : merged      ? ", in a merged BLAS"
                    : in_tlas     ? ", in the TLAS"
                                  : ", not traced",
                    e.alpha ? ", alpha" : "",
                    e.alpha_tested && !e.alpha ? ", alpha-tested (unknown)" : "",
                    i < blas.size() && blas[i].update_scratch ? ", updatable" : "",
                    refitted ? ", refitted this frame" : "", e.dynamic ? ", dynamic" : "",
                    i < blas.size() ? (unsigned long long)blas[i].address : 0ull);
    }
    std::printf("  %u entries crossed; animated BLAS %s (%u triangles), animated alpha BLAS %s, "
                "held BLAS %s (%u triangles)\n",
                crossed, dynamic_live ? "in the TLAS" : "off", dynamic_triangles,
                dynamic_alpha_live ? "in the TLAS" : "off",
                held_live ? "in the TLAS" : "off", held_triangles);
}

// --- Merged static BLAS (docs/RT_SHADOWS.md, "Merged static BLAS") ---
//
// Every static entry is its own TLAS instance in world space, so their boxes overlap and a ray
// enters every BLAS whose box it crosses, often dozens. The static opaque entries of a cell
// (cell_metres a side) go into one BLAS, a geometry per entry from the lowest member's index on
// (empty geometries for the entries between), and the TLAS holds that instance instead of
// theirs. The shaders read entry = custom index + geometry index. The per-entry BLAS stay (the
// debug view, DescribeRay, entries that leave the set).
//
// Membership follows the entries' state each frame: an eligible entry not in its cell's BLAS
// is an addition, a member no longer eligible (evicted, hidden, gone, superseded, animated,
// learned glass) a removal. A cell with a removal rebuilds soon (the member is traced until
// then); additions wait until the cell's set has not changed for MergeStableFrames (or
// MergeMaxWait since the first one), so a streaming burst costs one build. One cell a frame.
// A build goes into a buffer of its own, its compacted size is queried, and the BLAS is then
// copied into a buffer of that size (CompactMerged). An entry that flips out of the set
// repeatedly (LOD alternatives) stays a per-entry instance. Large pieces belong in the cells
// too: as per-entry instances, their boxes are so big that nearly every ray enters them.

bool RtAccel::MergeEligible(u32 i, const Rt::Entry& e) const {
    if (!merge_enabled || i >= blas.size() || i >= merge.size() || !blas[i].address ||
        built_serial[i] != e.serial || blas[i].update_scratch || !merge[i].positions ||
        merge[i].flips >= MergeFlipsUnstable) {
        return false;
    }
    if (!e.bounded || e.dynamic || e.hidden || e.gone || e.superseded || e.probation ||
        e.evicted || e.alpha_tested || e.ForwardPane() || IsMarkedHidden(i)) {
        return false;
    }
    if (glass_through && i < marked_glass.size() && marked_glass[i]) {
        return false; // MaskGlass: its own instance
    }
    return true;
}

#ifndef BB_PT_PUBLIC
bool RtAccel::FoliageMergeEligible(u32 i, const Rt::Entry& e, u32 marks) const {
    constexpr u32 ExcludedMarks = RtMeshMarks::NotFoliage | RtMeshMarks::Glass |
                                  RtMeshMarks::TintedWindow | RtMeshMarks::Mirror |
                                  RtMeshMarks::Water | RtMeshMarks::Cloth;
    if (!merge_foliage || i >= blas.size() || !blas[i].address || built_serial[i] != e.serial ||
        !cache.VertexAddress() || !cache.IndexAddress() || !cache.AlphaTable() ||
        (marks & ExcludedMarks) || IsMarkedHidden(i) ||
        (i < marked_glass.size() && marked_glass[i]) ||
        (i < marked_tinted_panes.size() && marked_tinted_panes[i])) {
        return false;
    }
    const auto& b = blas[i];
    return Rt::FoliagePositionsStable(frame, b.foliage_write_frame, b.foliage_build_frame,
                                      MergeStableFrames) &&
           Rt::CanMergeFoliage(e, RtGeometryCache::WorldRingVertices, RtGeometryCache::AlphaVertices,
                              Rt::Budget{}.indices);
}

bool RtAccel::RetireStaleFoliage(const RtMeshMarks* marks, bool check_marks) {
    if (!merge_foliage_cells_live) {
        return false;
    }
    bool changed = false;
    merge_foliage_cells_live = false;
    const auto entries = cache.Entries();
    for (auto& cell : cells) {
        if (!cell.foliage || !cell.address) {
            continue;
        }
        const bool stale = std::ranges::any_of(cell.members, [&](u32 i) {
            const auto& m = merge[i];
            const u32 word = check_marks ? (marks ? marks->CurrentEntryMarks(i).value_or(0) : 0)
                                         : m.foliage_marks;
            return i >= entries.size() || m.serial != entries[i].serial ||
                   word != m.foliage_marks || !FoliageMergeEligible(i, entries[i], word);
        });
        if (stale) {
            RetireMergedBlas(cell);
        } else {
            merge_foliage_cells_live = true;
        }
        changed |= stale;
    }
    return changed;
}

void RtAccel::ReportFoliageMerge() const {
    u64 groups = 0, members = 0, triangles = 0, bytes = 0, builds = 0;
    for (const auto& cell : cells) {
        if (!cell.foliage) {
            continue;
        }
        groups += cell.address != 0;
        members += cell.members.size();
        triangles += cell.triangles;
        bytes += cell.transient ? cell.transient->size : cell.storage_size;
        builds += cell.builds;
    }
    std::printf("RT accel: foliage groups %s (%.0f m cells), %llu live with %llu entries and "
                "%llu triangles, %llu builds, %.2f MiB\n",
                merge_foliage ? "on" : "off", FoliageCellMetres, (unsigned long long)groups,
                (unsigned long long)members, (unsigned long long)triangles,
                (unsigned long long)builds, double(bytes) / (1 << 20));
}
#endif

int RtAccel::CellOf(const Rt::Entry& e, bool foliage) {
    std::array<int, 3> coord{};
    // Smaller foliage cells keep their combined bounds close to the leaf meshes.
    const float metres = foliage ? FoliageCellMetres : cell_metres;
    for (int k = 0; k < 3; ++k) {
        // The grid is shifted by half a cell: Hunter's Dream lies around the world origin,
        // and a cell corner there would split it into eight cells.
        const float centre = 0.5f * (e.min[k] + e.max[k]) + 0.5f * metres;
        coord[k] = int(std::floor(centre / metres));
    }
    const auto pack = [](int v) { return u64(u32(v + (1 << 20)) & 0x1fffffu); };
    const u64 key = pack(coord[0]) | (pack(coord[1]) << 21) | (pack(coord[2]) << 42) |
                    (u64(foliage) << 63);
    if (const auto it = cell_index.find(key); it != cell_index.end()) {
        return it->second;
    }
    MergeCell cell;
    cell.coord = coord;
    cell.foliage = foliage;
    cells.push_back(std::move(cell));
    cell_index.emplace(key, int(cells.size() - 1));
    return int(cells.size() - 1);
}

std::optional<RtAccel::CompactedPlace> RtAccel::AllocatePositions(u64 size) {
    size = AlignUp(size, 256);
    for (auto& chunk : position_chunks) {
        if (const auto offset = chunk->space.Allocate(size)) {
            positions_bytes += size;
            return CompactedPlace{chunk->buffer->buffer, *offset, chunk.get(), size};
        }
    }
    const u64 bytes = std::max(size, PositionChunkBytes);
    auto buffer = RtBuffer::Create(instance, bytes,
                                   vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
                                       vk::BufferUsageFlagBits::eTransferDst,
                                   RtBuffer::Memory::Device);
    if (!buffer) {
        return std::nullopt;
    }
    position_chunks.push_back(
        std::make_unique<Chunk>(Chunk{std::move(buffer), Rt::RangeAllocator{bytes}}));
    auto& chunk = *position_chunks.back();
    const u64 offset = *chunk.space.Allocate(size);
    positions_bytes += size;
    return CompactedPlace{chunk.buffer->buffer, offset, &chunk, size};
}

bool RtAccel::MergeFrame([[maybe_unused]] const RtMeshMarks* marks) {
    if (!merge_enabled) {
        return false;
    }
    if (merge.size() < blas.size()) {
        merge.resize(blas.size());
    }
    const auto entries = cache.Entries();
    for (auto& cell : cells) {
        cell.adds = cell.removes = 0;
    }
    for (u32 i = 0; i < blas.size() && i < entries.size(); ++i) {
        auto& m = merge[i];
        const auto& e = entries[i];
        if (m.cell >= 0 && m.serial != e.serial) {
            if (m.live) {
                // The slot was reused while its old entry's geometry is still in the cell's
                // BLAS: that is a removal, though the new entry may already look eligible (the
                // ghost would trace under the new entry's index, and the new one not at all).
                ++cells[m.cell].removes;
                merge_ghosts += m.eligible ? 1 : 0; // once each (the verdict stays false)
                m.eligible = false;
                continue;
            }
            m.cell = -1; // the new entry's box picks its own cell
        }
        bool foliage = false;
#ifndef BB_PT_PUBLIC
        foliage = merge_foliage && e.alpha_tested;
        if (foliage) {
            m.foliage_marks = marks ? marks->CurrentEntryMarks(i).value_or(0) : 0;
        }
        const bool eligible = foliage ? FoliageMergeEligible(i, e, m.foliage_marks)
                                      : MergeEligible(i, e);
#else
        const bool eligible = MergeEligible(i, e);
#endif
        if (eligible && m.cell < 0) {
            m.cell = CellOf(e, foliage);
            m.serial = e.serial;
        }
        if (m.cell < 0) {
            continue;
        }
        if (m.live && !eligible && m.eligible && !e.evicted && !e.gone && m.flips < 255) {
            ++m.flips; // an LOD alternative hidden again: unstable
        }
        m.eligible = eligible;
        auto& cell = cells[m.cell];
        if (eligible && !m.live) {
            ++cell.adds;
        } else if (!eligible && m.live) {
            ++cell.removes;
        }
    }
    bool changed = CompactMerged();
    // One build a frame: a cell that lost a member first, then the cell whose additions have
    // settled (or waited long enough), the most additions first.
    int chosen = -1;
    u32 best = 0;
    bool waited = false;
    for (int c = 0; c < int(cells.size()); ++c) {
        auto& cell = cells[c];
        if (cell.adds == 0) {
            cell.first_pending = 0;
        } else if (cell.first_pending == 0) {
            cell.first_pending = frame;
            cell.last_change = frame;
        }
        if (cell.adds != cell.builds_adds_seen) {
            cell.builds_adds_seen = cell.adds;
            cell.last_change = frame;
        }
        if (frame < cell.retry_after) {
            continue;
        }
        if (cell.removes && cell.address && frame < cell.built_frame + MergeRemovalCooldown) {
            continue; // rebuilt moments ago: its removals gather
        }
        if (cell.removes) {
            if (chosen < 0 || !cells[chosen].removes || cell.removes > best) {
                chosen = c;
                best = cell.removes;
            }
            continue;
        }
        if (chosen >= 0 && cells[chosen].removes) {
            continue;
        }
        const bool settled = frame - cell.last_change >= MergeStableFrames;
        const bool overdue = frame - cell.first_pending >= MergeMaxWait;
        // Opaque work keeps priority. A foliage cell without a BLAS needs two members.
        if (cell.foliage && ((!cell.address && cell.adds < 2) ||
                             (chosen >= 0 && !cells[chosen].foliage))) {
            continue;
        }
        if (cell.adds && (settled || overdue) &&
            (cell.adds > best || (!cell.foliage && chosen >= 0 && cells[chosen].foliage))) {
            chosen = c;
            best = cell.adds;
            waited = overdue && !settled;
        }
    }
    if (chosen >= 0) {
        auto& cell = cells[chosen];
        cell.removes ? ++merge_builds_removed : waited ? ++merge_builds_waited
                                                         : ++merge_builds_added;
        auto& work = recent_work[frame % recent_work.size()];
        work.merged_cell = chosen;
        work.merged_removal = cell.removes != 0;
        BuildMergedCell(u32(chosen));
        work.merged_triangles = cells[chosen].triangles;
        changed = true;
    }
    return changed;
}

void RtAccel::RetireMergedBlas(MergeCell& cell) {
    const u64 tick = scheduler.CurrentTick();
    if (cell.handle) {
        retired.push_back({std::move(cell.handle), nullptr, 0, 0, tick});
        merged_bytes -= std::min(merged_bytes, cell.storage_size);
    }
    if (cell.compacted) {
        retired_buffers.emplace_back(std::move(cell.compacted), tick);
    }
    if (cell.transient) {
        merged_bytes -= std::min(merged_bytes, cell.transient->size);
        retired_buffers.emplace_back(std::move(cell.transient), tick);
    }
    cell.address = 0;
    cell.storage_size = 0;
    cell.query = NoQuery;
    for (const u32 i : cell.members) {
        if (i < merge.size()) {
            merge[i].live = false;
        }
    }
    cell.members.clear();
    cell.triangles = 0;
}

void RtAccel::BuildMergedCell(u32 index) {
    auto& cell = cells[index];
    const auto entries = cache.Entries();
    std::vector<u32> members;
    for (u32 i = 0; i < merge.size() && i < entries.size(); ++i) {
        if (merge[i].cell == int(index) && merge[i].eligible) {
            members.push_back(i);
        }
    }
    const auto device = instance.GetDevice();
    if (members.empty() || (cell.foliage && members.size() < 2)) {
        RetireMergedBlas(cell);
        return;
    }
    const u32 base = members.front(), span = members.back() - base + 1;
    // One geometry per entry index from the lowest member to the highest; the entries between
    // that are not members get an empty geometry (primitiveCount 0), so that entry = base +
    // geometry index holds.
    const vk::AccelerationStructureGeometryKHR empty =
        Triangles(cache.VertexAddress(), 1, cache.IndexAddress());
    std::vector<vk::AccelerationStructureGeometryKHR> geometries(span, empty);
    std::vector<u32> counts(span, 0);
    u32 triangles = 0;
    std::array<float, 3> min{1e30f, 1e30f, 1e30f}, max{-1e30f, -1e30f, -1e30f};
    for (const u32 i : members) {
        const auto& e = entries[i];
        const auto& m = merge[i];
        const u64 vertices = cell.foliage
                                 ? cache.VertexAddress() + e.vertex_offset * BytesPerWorld
                                 : m.positions->buffer->address + m.positions_offset;
        const u64 indices = cache.IndexAddress() + e.index_offset * 4;
        geometries[i - base] = Triangles(vertices, e.vertices, indices);
        counts[i - base] = e.indices / 3;
        triangles += e.indices / 3;
        for (int k = 0; k < 3; ++k) {
            min[k] = std::min(min[k], e.min[k]);
            max[k] = std::max(max[k], e.max[k]);
        }
    }
    if (cell.foliage && triangles > instance.GetAccelerationStructureProperties().maxPrimitiveCount) {
        cell.retry_after = frame + MergeMaxWait;
        return;
    }
    const auto flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                       vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction | blas_flags;
    const vk::AccelerationStructureBuildGeometryInfoKHR size_info{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = flags,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = span,
        .pGeometries = geometries.data(),
    };
    const auto sizes = device.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, size_info, counts);
    const u64 scratch_needed = sizes.buildScratchSize + scratch_alignment;
    if (scratch_needed > MergeScratchMax) {
        if (!merge_scratch_logged) {
            merge_scratch_logged = true;
            std::printf("RT accel: merged cell (%d %d %d) needs %llu MiB of build scratch, "
                        "left per entry (BB_RT_MERGE_CELL smaller)\n",
                        cell.coord[0], cell.coord[1], cell.coord[2],
                        (unsigned long long)(scratch_needed >> 20));
        }
        // Its members go back to per-entry instances; tried again later.
        RetireMergedBlas(cell);
        cell.retry_after = frame + MergeMaxWait;
        return;
    }
    if (!merge_scratch || merge_scratch->size < scratch_needed) {
        // The last build (a frame or two ago) may still be using the old scratch: retire it.
        if (merge_scratch) {
            retired_buffers.emplace_back(std::move(merge_scratch), scheduler.CurrentTick());
        }
        merge_scratch = RtBuffer::Create(instance, scratch_needed, {}, RtBuffer::Memory::Device);
        if (!merge_scratch) {
            return;
        }
    }
    auto transient = RtBuffer::Create(instance, sizes.accelerationStructureSize,
                                      vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR,
                                      RtBuffer::Memory::Device);
    if (!transient) {
        return;
    }
    auto handle = Check(device.createAccelerationStructureKHRUnique({
        .buffer = transient->buffer,
        .size = sizes.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
    }));
    const u64 address = device.getAccelerationStructureAddressKHR({.accelerationStructure = *handle});
    RetireMergedBlas(cell);
    cell.handle = std::move(handle);
    cell.transient = std::move(transient);
    cell.address = address;
    cell.query = merge_next_query++ % MergeQueries;
    cell.build_tick = scheduler.CurrentTick();
    cell.built_frame = frame;
    cell.members = std::move(members);
    cell.base = base;
    cell.triangles = triangles;
    cell.min = min;
    cell.max = max;
    ++cell.builds;
    ++merge_builds;
#ifndef BB_PT_PUBLIC
    merge_foliage_cells_live |= cell.foliage;
#endif
    merged_bytes += sizes.accelerationStructureSize;
    for (const u32 i : cell.members) {
        merge[i].live = true;
    }
    const u64 scratch_address = AlignUp(merge_scratch->address, scratch_alignment);
    const RtProfileScope profile{"RT merged BLAS build"};
    scheduler.EndRendering();
    scheduler.Record([geometries = std::move(geometries), counts = std::move(counts),
                      scratch_address, flags, dst = *cell.handle, pool = *merge_queries,
                      query = cell.query, foliage = cell.foliage](vk::CommandBuffer cmd) {
        // Opaque positions were copied by transfer; foliage positions come from conversion
        // compute writes. Also order earlier uses of the scratch and the retired BLAS.
        // RecordPushes orders this build's vertex reads before subsequent refit writes.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite |
                             (foliage ? vk::AccessFlags2{vk::AccessFlagBits2::eShaderWrite}
                                      : vk::AccessFlags2{}) |
                             vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR |
                             (foliage ? vk::AccessFlags2{vk::AccessFlagBits2::eShaderRead}
                                      : vk::AccessFlags2{}),
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        std::vector<vk::AccelerationStructureBuildRangeInfoKHR> ranges(counts.size());
        for (size_t g = 0; g < counts.size(); ++g) {
            ranges[g] = {.primitiveCount = counts[g]};
        }
        const vk::AccelerationStructureBuildGeometryInfoKHR info{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = dst,
            .geometryCount = u32(geometries.size()),
            .pGeometries = geometries.data(),
            .scratchData = {.deviceAddress = scratch_address},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR* range_ptr = ranges.data();
        cmd.resetQueryPool(pool, query, 1);
        cmd.buildAccelerationStructuresKHR(info, range_ptr);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        cmd.writeAccelerationStructuresPropertiesKHR(
            dst, vk::QueryType::eAccelerationStructureCompactedSizeKHR, pool, query);
    });
}

// Finished merged builds move into a buffer of their compacted size (one copy each).
bool RtAccel::CompactMerged() {
    const auto device = instance.GetDevice();
    struct Copy {
        vk::AccelerationStructureKHR src, dst;
    };
    std::vector<Copy> copies;
    for (auto& cell : cells) {
        if (!cell.transient || cell.query == NoQuery || !scheduler.IsFree(cell.build_tick)) {
            continue;
        }
        u64 size = 0;
        const auto result = device.getQueryPoolResults(
            *merge_queries, cell.query, 1, sizeof(size), &size, sizeof(size),
            vk::QueryResultFlagBits::e64);
        if (result != vk::Result::eSuccess || size == 0 || size > cell.transient->size) {
            cell.query = NoQuery; // keep the uncompacted build
            continue;
        }
        auto buffer = RtBuffer::Create(instance, size,
                                       vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR,
                                       RtBuffer::Memory::Device);
        if (!buffer) {
            break; // out of memory: try again later
        }
        auto compacted = Check(device.createAccelerationStructureKHRUnique({
            .buffer = buffer->buffer,
            .size = size,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
        copies.push_back({*cell.handle, *compacted});
        const u64 tick = scheduler.CurrentTick();
        retired.push_back({std::move(cell.handle), nullptr, 0, 0, tick});
        merged_bytes -= std::min(merged_bytes, cell.transient->size);
        retired_buffers.emplace_back(std::move(cell.transient), tick);
        cell.handle = std::move(compacted);
        cell.compacted = std::move(buffer);
        cell.storage_size = size;
        cell.address =
            device.getAccelerationStructureAddressKHR({.accelerationStructure = *cell.handle});
        cell.query = NoQuery;
        merged_bytes += size;
    }
    if (copies.empty()) {
        return false;
    }
    const RtProfileScope profile{"RT merged BLAS compaction"};
    scheduler.EndRendering();
    scheduler.Record([copies = std::move(copies)](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        for (const auto& copy : copies) {
            cmd.copyAccelerationStructureKHR({
                .src = copy.src,
                .dst = copy.dst,
                .mode = vk::CopyAccelerationStructureModeKHR::eCompact,
            });
        }
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
    return true;
}

std::string RtAccel::Status(u32 entry) const {
    // Mirrors BuildTlas's inclusion: what actually traces this entry right now.
    if (IsMarkedHidden(entry)) {
        return "hidden by mesh mark";
    }
    if (std::ranges::binary_search(replaced_tree_entries, entry)) {
        return "replaced by a live tree (cached instance omitted)";
    }
    if (entry >= blas.size()) {
        return "beyond the BLAS table";
    }
    if (!blas[entry].address) {
        return "NO BLAS (not in the TLAS, no flag says so)";
    }
    const auto entries = cache.Entries();
    if (entry < merge.size() && merge[entry].live) {
        if (entry < entries.size() && merge[entry].serial != entries[entry].serial) {
            return fmt::format("merged cell {} holds the slot's OLD entry (reused, rebuild "
                               "pending): hits there are a ghost, this entry untraced",
                               merge[entry].cell);
        }
        return fmt::format("merged cell {} (flips {})", merge[entry].cell, merge[entry].flips);
    }
    if (entry < entries.size()) {
        const auto& e = entries[entry];
        if (e.dynamic || e.hidden || e.gone || e.superseded || e.probation || e.evicted ||
            built_serial[entry] != e.serial) {
            return "flagged out of the TLAS";
        }
    }
    if (glass_through && entry < marked_glass.size() && marked_glass[entry]) {
        return "per-entry, GLASS mask (shadow rays pass)";
    }
    const u32 flips = entry < merge.size() ? merge[entry].flips : 0;
    return flips ? fmt::format("per-entry (flips {})", flips) : "per-entry";
}

void RtAccel::ReportMerged() {
    if (!merge_enabled || frame % 600 != 0 || cells.empty()) {
        return;
    }
    u32 live_cells = 0, members = 0, pending = 0, unstable = 0, per_entry = 0;
    u64 triangles = 0;
    bool has_foliage_cells = false;
    for (const auto& cell : cells) {
        has_foliage_cells |= cell.foliage;
        live_cells += cell.address ? 1 : 0;
        members += u32(cell.members.size());
        triangles += cell.triangles;
        pending += cell.adds;
    }
    const auto entries = cache.Entries();
    for (u32 i = 0; i < blas.size() && i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (i < merge.size() && merge[i].flips >= MergeFlipsUnstable) {
            ++unstable;
        }
        if (blas[i].address && built_serial[i] == e.serial && !e.evicted && !e.dynamic &&
            !e.hidden && !e.gone && !e.superseded && !e.probation &&
            !(i < merge.size() && merge[i].live) && !IsMarkedHidden(i)) {
            ++per_entry;
        }
    }
    std::printf("RT accel: merged: %u cells live of %zu (%.0f m%s), %u entries in them (%llu "
                "triangles, %.1f MiB) and %u per-entry instances; %u additions pending, %u "
                "entries unstable (left out); builds %llu (%llu for additions, %llu for "
                "removals, %llu after waiting); positions kept %.1f MiB; %llu reused-slot "
                "ghosts removed\n",
                live_cells, cells.size(), cell_metres, has_foliage_cells ? " opaque grid" : "",
                members, (unsigned long long)triangles,
                double(merged_bytes) / (1 << 20), per_entry, pending, unstable,
                (unsigned long long)merge_builds, (unsigned long long)merge_builds_added,
                (unsigned long long)merge_builds_removed,
                (unsigned long long)merge_builds_waited, double(positions_bytes) / (1 << 20),
                (unsigned long long)merge_ghosts);
}

void RtAccel::BuildTlas() {
    replaced_tree_entries.clear();
    const u32 slot = u32(tlas_builds++ % InstanceSlots);
    if (instance_ticks[slot]) {
        scheduler.Wait(instance_ticks[slot]);
        instance_ticks[slot] = 0;
    }
    auto* out = reinterpret_cast<VkAccelerationStructureInstanceKHR*>(instances->mapped) +
                size_t(slot) * MaxInstances;
    // A combined lamp ray sees every triangle as a candidate. Tag the instances that
    // actually have opacity data so it never indexes the alpha table for opaque geometry.
#ifndef BB_PT_PUBLIC
    constexpr u32 RasterAlpha = 8; // rt_bounce.comp LampCoreBlocked
    static_assert((RasterAlpha & (Rt::RasterCullBack | Rt::RasterFrontCw | RasterMerged)) == 0);
#else
    constexpr u32 RasterAlpha = 0;
#endif
    const auto entries = cache.Entries();
#ifndef BB_PT_PUBLIC
    glass_coverage.Clear();
    glass_merged_cells.assign(marked_glass_indices.empty() ? 0 : cells.size(), 0);
    bool marked_dynamic = false;
    for (const u32 i : marked_glass_indices) {
        if (i < merge.size() && merge[i].live) {
            glass_merged_cells[merge[i].cell] = 1;
        }
        marked_dynamic |= i < entries.size() && !entries[i].evicted && entries[i].dynamic;
    }
#endif
    u32 count = 0;
    // The merged cells first (one instance each; their members have no instance of their own).
    for (size_t index = 0; index < cells.size(); ++index) {
        const auto& cell = cells[index];
        if (!cell.address || count >= MaxInstances) {
            continue;
        }
        VkAccelerationStructureInstanceKHR& instance_data = out[count++];
        instance_data = {};
        instance_data.transform.matrix[0][0] = 1.0f;
        instance_data.transform.matrix[1][1] = 1.0f;
        instance_data.transform.matrix[2][2] = 1.0f;
        instance_data.instanceCustomIndex = cell.base; // entry = base + geometry index
        instance_data.mask = cell.foliage ? MaskAlphaTested : MaskOpaque;
        instance_data.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                              (cell.foliage ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR
                                            : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
        instance_data.instanceShaderBindingTableRecordOffset =
            RasterMerged | (cell.foliage ? RasterAlpha : 0u);
        instance_data.accelerationStructureReference = cell.address;
#ifndef BB_PT_PUBLIC
        // A marked mesh can still be inside a merged BLAS while its removal waits.
        if (!glass_merged_cells.empty() && glass_merged_cells[index]) {
            glass_coverage.AddMarkedInstance(false, !cell.foliage, cell.min, cell.max);
        }
#endif
    }
    // BB_RT_NO_DYNAMIC leaves the animated meshes out of the TLAS: bit 0 the opaque ones, bit 1
    // the alpha-tested ones (hair, capes). This isolates either group during hang diagnosis.
    static const int no_dynamic = [] {
        const char* env = std::getenv("BB_RT_NO_DYNAMIC");
        const int v = env ? std::atoi(env) : 0;
        if (v) {
            std::printf("RT accel: BB_RT_NO_DYNAMIC=%d: animated meshes left out of the TLAS "
                        "(opaque %d, alpha-tested %d)\n",
                        v, v & 1, (v >> 1) & 1);
        }
        return v;
    }();
    const auto eligible = [&](u32 i) {
        const auto& entry = entries[i];
        return blas[i].address && built_serial[i] == entry.serial && !entry.evicted &&
               !entry.dynamic && !entry.hidden && !entry.gone && !entry.superseded &&
               !entry.probation && (i >= merge.size() || !merge[i].live) && !IsMarkedHidden(i);
    };
    // Verify room for the live alpha BLAS before omitting any cached caster. Near capacity,
    // count eligible entries because merged and missing BLASes do not use a per-entry slot.
    const u32 opaque_slots = !(no_dynamic & 1) ? u32(dynamic_live) + u32(held_live) : 0;
    const u32 dynamic_slots = opaque_slots + 1;
    bool replace_trees =
        dynamic_alpha_live && !(no_dynamic & 2) && cache.HasLiveTreeSamples();
    if (replace_trees && count + blas.size() + dynamic_slots > MaxInstances) {
        u32 total = count + dynamic_slots;
        for (u32 i = 0; i < blas.size() && total <= MaxInstances; ++i) {
            total += eligible(i);
        }
        replace_trees = total <= MaxInstances;
    }
    for (u32 i = 0; i < blas.size() && count < MaxInstances; ++i) {
        if (!eligible(i)) {
            continue;
        }
        const auto& entry = entries[i];
        const bool marked_as_glass = i < marked_glass.size() && marked_glass[i];
        const bool tinted = i < marked_tinted_panes.size() && marked_tinted_panes[i];
        if (replace_trees && !marked_as_glass && !tinted && cache.LiveTreeReplaces(entry)) {
            replaced_tree_entries.push_back(i);
            continue;
        }
        VkAccelerationStructureInstanceKHR& instance_data = out[count++];
        instance_data = {};
        instance_data.transform.matrix[0][0] = 1.0f; // world positions: identity
        instance_data.transform.matrix[1][1] = 1.0f;
        instance_data.transform.matrix[2][2] = 1.0f;
        instance_data.instanceCustomIndex = i; // cache entry index
        // Alpha-tested entries: rays test the alpha on candidate hits (non-opaque) when the
        // entry has alpha vertices, else they are kept out of shadows (MaskAlphaUnknown).
        // Glass: the meshes marked Glass (SetMarkedGlass).
        const bool glass = glass_through && marked_as_glass;
        if (entry.ForwardPane()) {
            // Keep the pane pickable and use its explicit mark to admit lighting rays.
            instance_data.mask = Rt::ForwardPaneMask(glass, tinted);
        } else {
            instance_data.mask = glass                 ? MaskGlass
                                 : !entry.alpha_tested ? MaskOpaque
                                 : entry.alpha         ? MaskAlphaTested
                                                       : MaskAlphaUnknown;
        }
        instance_data.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                              (entry.alpha ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR
                                           : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
        // Ray queries use no shader binding table: its record offset carries the game's raster
        // state (Rt::Entry::raster) to the rays (rt_bounce.comp HiddenLayer).
        instance_data.instanceShaderBindingTableRecordOffset =
            entry.raster | (entry.alpha ? RasterAlpha : 0u);
        instance_data.accelerationStructureReference = blas[i].address;
#ifndef BB_PT_PUBLIC
        if (marked_as_glass) {
            // Animated refits can move outside the cache's last box.
            const bool bounded = entry.bounded && !entry.movable && !blas[i].update_scratch;
            glass_coverage.AddMarkedInstance((instance_data.mask & MaskGlass) != 0, bounded,
                                             entry.min, entry.max);
        }
#endif
    }
#ifndef BB_PT_PUBLIC
    const u32 static_count = count;
#endif
    if (dynamic_live && !(no_dynamic & 1) && count < MaxInstances) {
        VkAccelerationStructureInstanceKHR& instance_data = out[count++];
        instance_data = {};
        instance_data.transform.matrix[0][0] = 1.0f;
        instance_data.transform.matrix[1][1] = 1.0f;
        instance_data.transform.matrix[2][2] = 1.0f;
        instance_data.instanceCustomIndex = DynamicCustomIndex;
        instance_data.mask = MaskDynamic;
        instance_data.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                              VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
        instance_data.accelerationStructureReference = dynamic_address;
    }
    if (held_live && !(no_dynamic & 1) && count < MaxInstances) {
        // Culled animated meshes at their last pose: they occlude like the dynamic instance
        // (rt_bounce.comp SurfaceHeld shades their hits without this frame's draws).
        VkAccelerationStructureInstanceKHR& instance_data = out[count++];
        instance_data = {};
        instance_data.transform.matrix[0][0] = 1.0f;
        instance_data.transform.matrix[1][1] = 1.0f;
        instance_data.transform.matrix[2][2] = 1.0f;
        instance_data.instanceCustomIndex = HeldCustomIndex;
        instance_data.mask = MaskDynamic;
        instance_data.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                              VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
        instance_data.accelerationStructureReference = held_address;
    }
    if (dynamic_alpha_live && !(no_dynamic & 2) && count < MaxInstances) {
        VkAccelerationStructureInstanceKHR& instance_data = out[count++];
        instance_data = {};
        instance_data.transform.matrix[0][0] = 1.0f;
        instance_data.transform.matrix[1][1] = 1.0f;
        instance_data.transform.matrix[2][2] = 1.0f;
        // Alpha table row 1 + custom + geometry index (rt_bounce.comp).
        instance_data.instanceCustomIndex = dynamic_alpha_custom;
        instance_data.mask = MaskDynamicAlpha;
        instance_data.instanceShaderBindingTableRecordOffset = RasterAlpha;
        instance_data.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                              VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
        instance_data.accelerationStructureReference = dynamic_alpha_address;
    }
#ifndef BB_PT_PUBLIC
    // The animated BLASes combine multiple draws and carry no cache entry bounds.
    if (marked_dynamic && count != static_count) {
        glass_coverage.SetUncertain();
    }
#endif
    tlas_instances = count;
    ++tlas_generation;
    instance_ticks[slot] = scheduler.CurrentTick();
    const u64 instance_address =
        instances->address + u64(slot) * MaxInstances * sizeof(VkAccelerationStructureInstanceKHR);
    const u64 scratch_address = AlignUp(tlas_scratch->address, scratch_alignment);
    const RtProfileScope profile{"RT TLAS build"};
    scheduler.EndRendering();
    scheduler.Record([dst = *tlas, instance_address, scratch_address,
                      count](vk::CommandBuffer cmd) {
        // Last frames' ray queries may still read the TLAS being rebuilt.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        const auto geometry = Instances(instance_address);
        const vk::AccelerationStructureBuildGeometryInfoKHR info{
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = dst,
            .geometryCount = 1,
            .pGeometries = &geometry,
            .scratchData = {.deviceAddress = scratch_address},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR range{.primitiveCount = count};
        const vk::AccelerationStructureBuildRangeInfoKHR* range_ptr = &range;
        cmd.buildAccelerationStructuresKHR(info, range_ptr);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
    ReportWatched();
}

void RtAccel::WatchLamps(const std::vector<std::array<float, 4>>& lamps) {
    const auto entries = cache.Entries();
    std::vector<u32> next;
    for (u32 i = 0; i < entries.size() && next.size() < MaxWatched; ++i) {
        const auto& e = entries[i];
        if (e.evicted || !e.bounded) {
            continue;
        }
        float extent = 0.0f;
        for (int k = 0; k < 3; ++k) {
            extent = std::max(extent, e.max[k] - e.min[k]);
        }
        if (extent > 4.0f) {
            continue;
        }
        bool close_by = false;
        for (size_t l = 0; l < lamps.size() && !close_by; ++l) {
            float gap = 0.0f;
            for (int k = 0; k < 3; ++k) {
                const float d = std::max({e.min[k] - lamps[l][k], 0.0f, lamps[l][k] - e.max[k]});
                gap += d * d;
            }
            close_by = gap <= 1.0f;
        }
        if (close_by) {
            next.push_back(i);
        }
    }
    // The ones still watched keep their last status; a new one is logged at its first build.
    std::vector<std::string> status(next.size());
    for (size_t n = 0; n < next.size(); ++n) {
        for (size_t o = 0; o < watched.size(); ++o) {
            if (watched[o] == next[n]) {
                status[n] = watched_status[o];
                break;
            }
        }
    }
    watched = std::move(next);
    watched_status = std::move(status);
}

void RtAccel::ReportWatched() {
    if (watched.empty()) {
        return;
    }
    const auto entries = cache.Entries();
    for (size_t n = 0; n < watched.size(); ++n) {
        std::string now = Status(watched[n]);
        if (now == watched_status[n]) {
            continue;
        }
        if (watch_logged < MaxWatchLinesLogged && watched[n] < entries.size()) {
            ++watch_logged;
            const auto& e = entries[watched[n]];
            std::printf("RT lamps: watch: frame %llu: entry %u (vs %08x ps %08x, %u tris%s, box "
                        "(%.1f %.1f %.1f)-(%.1f %.1f %.1f)): %s -> %s\n",
                        (unsigned long long)frame, watched[n], u32(e.key.shader),
                        u32(e.pixel_shader), e.indices / 3, e.alpha_tested ? " alpha" : "",
                        e.min[0], e.min[1], e.min[2], e.max[0], e.max[1], e.max[2],
                        watched_status[n].empty() ? "(new)" : watched_status[n].c_str(),
                        now.c_str());
        }
        watched_status[n] = std::move(now);
    }
}

void RtAccel::NoteDrawOfWatched(u64 draw_frame, u32 vs, u32 ps, u32 index_count,
                                u32 vertex_count, u32 instances, const char* outcome) {
    if (watched.empty() || draw_watch_logged >= MaxWatchLinesLogged) {
        return;
    }
    const auto entries = cache.Entries();
    for (size_t n = 0; n < watched.size(); ++n) {
        if (watched[n] >= entries.size()) {
            continue;
        }
        const auto& e = entries[watched[n]];
        if (!e.gone || e.indices != index_count || e.vertices != vertex_count) {
            continue;
        }
        ++draw_watch_logged;
        std::printf("RT lamps: watch: frame %llu: gone entry %u's model (%u tris, %u vertices) "
                    "drawn by vs %08x ps %08x x %u: %s\n",
                    (unsigned long long)draw_frame, watched[n], index_count / 3, vertex_count,
                    vs, ps, instances, outcome);
        return;
    }
}

bool RtAccel::SetMarkedGlass(u64 generation, const std::vector<u32>& glass,
                           std::span<const u32> marks) {
    if (!enabled || generation != cache_generation) {
        return false; // marks of an area left since
    }
    const auto entries = cache.Entries();
    std::vector<u8> now(entries.size(), 0);
    for (const u32 e : glass) {
        if (e < now.size()) {
            now[e] = 1;
        }
    }
    // Expand glass marks by mesh for legacy glass. Forward panes keep their exact marks.
    const auto mesh_of = [](const Rt::Entry& e) {
        return e.key.shader ^ (e.key.indices * 0x9e3779b97f4a7c15ull) ^
               (u64(e.key.index_count) << 1);
    };
    std::unordered_set<u64> meshes;
    for (size_t i = 0; i < now.size(); ++i) {
        if (now[i] && !entries[i].ForwardPane()) {
            meshes.insert(mesh_of(entries[i]));
        }
    }
    u32 same_mesh = 0;
    for (size_t i = 0; i < now.size(); ++i) {
        // A matching copy must not turn a locally excluded pane back into glass.
        const bool excluded = i < marks.size() &&
                              (marks[i] & (RtMeshMarks::NotGlass | RtMeshMarks::Mirror)) != 0;
        if (!now[i] && !excluded && !entries[i].dynamic && meshes.contains(mesh_of(entries[i])) &&
            !entries[i].ForwardPane()) {
            now[i] = 1;
            ++same_mesh;
        }
    }
    marked_glass.resize(entries.size(), 0);
    marked_tinted_panes.resize(entries.size(), 0);
    u32 added = 0, removed = 0, total = 0;
    for (size_t i = 0; i < now.size(); ++i) {
        added += now[i] && !marked_glass[i];
        removed += !now[i] && marked_glass[i];
        total += now[i];
        const bool tinted = i < marks.size() && (marks[i] & RtMeshMarks::TintedWindow) &&
                            entries[i].ForwardPane();
        glass_changed |= marked_tinted_panes[i] != tinted;
        marked_tinted_panes[i] = tinted;
    }
    if (added == 0 && removed == 0) {
        return false;
    }
    std::printf("RT glass: %u marked glass meshes (+%u, -%u; %u of them other placements "
                "of a marked mesh)\n",
                total, added, removed, same_mesh);
    u32 lines = 0;
#ifndef BB_PT_PUBLIC
    marked_glass_indices.clear();
#endif
    for (size_t i = 0; i < now.size(); ++i) {
#ifndef BB_PT_PUBLIC
        if (now[i]) {
            marked_glass_indices.push_back(u32(i));
        }
#endif
        if (now[i] && !marked_glass[i] && ++lines <= 16) {
            const auto& entry = entries[i];
            std::printf("RT glass:   + entry %zu: ps %08x, %u triangles, %.2f x %.2f x %.2f m "
                        "at (%.1f %.1f %.1f)\n",
                        i, u32(entry.pixel_shader), entry.indices / 3,
                        entry.max[0] - entry.min[0], entry.max[1] - entry.min[1],
                        entry.max[2] - entry.min[2], 0.5f * (entry.min[0] + entry.max[0]),
                        0.5f * (entry.min[1] + entry.max[1]),
                        0.5f * (entry.min[2] + entry.max[2]));
        }
    }
    for (size_t i = 0; i < now.size(); ++i) {
        if (!now[i] && marked_glass[i] && ++lines <= 24) {
            std::printf("RT glass:   - entry %zu: ps %08x\n", i, u32(entries[i].pixel_shader));
        }
    }
    marked_glass = std::move(now);
    glass_changed = true;
    return true;
}

void RtAccel::ReportOverlap(const std::array<float, 3>& camera) {
    if (overlap_calls++ % 600 != 0) {
        return;
    }
    const auto entries = cache.Entries();
    struct Box {
        u32 entry; ///< or the cell index when `cell`
        bool cell;
        std::array<float, 3> min, max;
    };
    std::vector<Box> boxes;
    u32 holding = 0; // boxes the camera is inside: every ray from it starts in them
    u32 merged_boxes = 0;
    const auto add = [&](u32 index, bool cell, const std::array<float, 3>& min,
                         const std::array<float, 3>& max) {
        boxes.push_back({index, cell, min, max});
        bool inside = true;
        for (int k = 0; k < 3; ++k) {
            inside &= camera[k] >= min[k] && camera[k] <= max[k];
        }
        holding += inside ? 1 : 0;
        merged_boxes += cell ? 1 : 0;
    };
    for (u32 c = 0; c < cells.size(); ++c) {
        if (cells[c].address) {
            add(c, true, cells[c].min, cells[c].max);
        }
    }
    for (u32 i = 0; i < blas.size() && i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!blas[i].address || built_serial[i] != e.serial || e.evicted || e.dynamic ||
            e.hidden || e.gone || e.superseded || e.probation || !e.bounded ||
            (i < merge.size() && merge[i].live) || IsMarkedHidden(i)) {
            continue;
        }
        add(i, false, e.min, e.max);
    }
    if (boxes.empty()) {
        return;
    }
    // Directions spread evenly over the sphere (a Fibonacci spiral; y is up), as long as the
    // path's indirect rays (SkyRayLength).
    constexpr u32 Rays = 256;
    constexpr float Length = 60.0f, Near = 8.0f;
    std::vector<u32> crossed_by(boxes.size(), 0);
    u64 crossed = 0, crossed_near = 0;
    u32 most = 0;
    std::array<u64, 3> band_crossed{}; // down, level, up
    std::array<u32, 3> band_rays{};
    for (u32 r = 0; r < Rays; ++r) {
        const float y = 1.0f - 2.0f * (float(r) + 0.5f) / float(Rays);
        const float ring = std::sqrt(std::max(0.0f, 1.0f - y * y));
        const float phi = 2.3999632f * float(r);
        const std::array<float, 3> d = {ring * std::cos(phi), y, ring * std::sin(phi)};
        u32 count = 0;
        for (size_t b = 0; b < boxes.size(); ++b) {
            float t0 = 0.0f, t1 = Length;
            for (int k = 0; k < 3 && t0 <= t1; ++k) {
                const float inv = 1.0f / d[k];
                float a = (boxes[b].min[k] - 0.01f - camera[k]) * inv;
                float c = (boxes[b].max[k] + 0.01f - camera[k]) * inv;
                if (a > c) {
                    std::swap(a, c);
                }
                t0 = std::max(t0, a);
                t1 = std::min(t1, c);
            }
            if (t0 <= t1) {
                ++count;
                ++crossed_by[b];
                crossed_near += t0 <= Near ? 1 : 0;
            }
        }
        crossed += count;
        most = std::max(most, count);
        const u32 band = y < -0.33f ? 0 : y > 0.33f ? 2 : 1;
        band_crossed[band] += count;
        ++band_rays[band];
    }
    const auto mean = [](u64 sum, u32 n) { return n ? double(sum) / double(n) : 0.0; };
    std::printf("RT accel: overlap from the camera (%.1f %.1f %.1f): %zu instance boxes (%u merged "
                "cells), %u hold the camera; a 60 m ray crosses %.1f boxes (most %u; down %.1f, "
                "level %.1f, up %.1f), %.1f of them starting within %.0f m\n",
                camera[0], camera[1], camera[2], boxes.size(), merged_boxes, holding,
                mean(crossed, Rays), most, mean(band_crossed[0], band_rays[0]),
                mean(band_crossed[1], band_rays[1]), mean(band_crossed[2], band_rays[2]),
                mean(crossed_near, Rays), Near);
    // The boxes most rays cross: big meshes, or one draw's instances spread over the map.
    std::vector<u32> order(boxes.size());
    for (u32 i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    const size_t top = std::min<size_t>(8, order.size());
    std::partial_sort(order.begin(), order.begin() + top, order.end(),
                      [&](u32 a, u32 b) { return crossed_by[a] > crossed_by[b]; });
    for (size_t k = 0; k < top; ++k) {
        const Box& box = boxes[order[k]];
        if (box.cell) {
            const auto& cell = cells[box.entry];
            std::printf("  merged cell (%d %d %d): %u%% of the rays, %zu entries, %u triangles, "
                        "box %.1f x %.1f x %.1f m\n",
                        cell.coord[0], cell.coord[1], cell.coord[2],
                        100 * crossed_by[order[k]] / Rays, cell.members.size(), cell.triangles,
                        box.max[0] - box.min[0], box.max[1] - box.min[1],
                        box.max[2] - box.min[2]);
            continue;
        }
        const auto& e = entries[box.entry];
        std::printf("  entry %u: %u%% of the rays, %u triangles, box %.1f x %.1f x %.1f m%s, "
                    "vs %08x ps %08x\n",
                    box.entry, 100 * crossed_by[order[k]] / Rays, e.indices / 3,
                    box.max[0] - box.min[0], box.max[1] - box.min[1], box.max[2] - box.min[2],
                    e.alpha_tested ? ", alpha-tested" : "", u32(e.key.shader),
                    u32(e.pixel_shader));
    }
}

void RtAccel::Report() {
    const u32 count = u32(blas.size());
    if (count == report_blas || frame % 120 != 0) {
        return;
    }
    const u64 compacted_triangles = built_triangles - updatable_triangles;
    u64 chunk_bytes = 0, chunk_used = 0;
    for (const auto& chunk : chunks) {
        chunk_bytes += chunk->space.Capacity();
        chunk_used += chunk->space.Used();
    }
    std::printf("RT accel: %u BLAS (+%u), %llu triangles, compacted %.1f MiB (%.1f B per "
                "triangle, %.0f%% of built), updatable %.1f MiB (%llu triangles) in %zu chunks "
                "(%.0f of %.0f MiB used), %zu staged; TLAS %u instances (animated meshes: %u "
                "triangles); RT buffers %.0f MiB device, %.0f MiB host\n",
                count, count - report_blas, (unsigned long long)built_triangles,
                double(compacted_bytes) / (1 << 20),
                compacted_triangles ? double(compacted_bytes) / double(compacted_triangles) : 0.0,
                compacted_from ? 100.0 * double(compacted_bytes) / double(compacted_from) : 0.0,
                double(updatable_bytes) / (1 << 20), (unsigned long long)updatable_triangles,
                chunks.size(), double(chunk_used) / (1 << 20), double(chunk_bytes) / (1 << 20),
                staged.size(), tlas_instances, dynamic_triangles,
                double(RtBuffer::device_bytes.load()) / (1 << 20),
                double(RtBuffer::host_bytes.load()) / (1 << 20));
    report_blas = count;
}

} // namespace Vulkan
