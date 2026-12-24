// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_GPU_PROFILE=1 timing of the RT stages (docs/RT_SHADOWS.md): GPU labels for the work
// they record, and CPU time of their hooks on the GPU thread.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

#include "video_core/renderer_vulkan/rt_breadcrumbs.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"

namespace Vulkan {

/// CPU time of the RT hooks on the GPU thread, printed every 600 frames. Scopes nest: a stage's
/// time includes the stages timed inside it.
class RtCpuProfile {
public:
    enum Stage : u32 {
        CaptureDraw,     ///< Rasterizer::RtCaptureDraw, all of it
        PaletteHash,     ///< whole-palette placement hash
        IndexRange,      ///< index range lookup (scan on a miss)
        Placements,      ///< RtInstancePlacements
        PrepareDraw,     ///< RtGeometryCache::PrepareDraw
        CacheFrameStart, ///< RtGeometryCache::OnFrameStart
        AccelFrameStart, ///< RtAccel::OnFrameStart
        Count,
    };

    static RtCpuProfile& Get() noexcept {
        static RtCpuProfile profile;
        return profile;
    }
    [[nodiscard]] bool Enabled() const noexcept {
        return GpuProfiler::Get() != nullptr;
    }
    void Add(Stage stage, u64 ns) noexcept {
        total_ns[stage] += ns;
        frame_ns[stage] += ns;
        ++calls[stage];
    }
    /// The static conversion recorded this frame (RtGeometryCache::RecordConversion): new
    /// captures and re-checks, with the invocations they dispatch (vertices or indices).
    void NoteConversion(u32 captures, u64 capture_threads, u32 rechecks, u64 recheck_threads) {
        conversion[0] += captures;
        conversion[1] += capture_threads;
        conversion[2] += rechecks;
        conversion[3] += recheck_threads;
    }
    /// Once a frame.
    void NextFrame() {
        if (!Enabled()) {
            return;
        }
        // The jitter is in single frames: the longest GPU-thread frame of the window and what
        // the hooks took in it, each stage's worst frame, the conversion's biggest frame.
        const auto now = std::chrono::steady_clock::now();
        if (last_frame != std::chrono::steady_clock::time_point{}) {
            const double wall = std::chrono::duration<double, std::milli>(now - last_frame).count();
            if (wall > worst_wall) {
                worst_wall = wall;
                worst_wall_stages = frame_ns;
            }
        }
        last_frame = now;
        for (u32 i = 0; i < Count; ++i) {
            worst_ns[i] = std::max(worst_ns[i], frame_ns[i]);
        }
        if (conversion[1] + conversion[3] > worst_conversion[1] + worst_conversion[3]) {
            worst_conversion = conversion;
        }
        frame_ns = {};
        conversion = {};
        if (++frames < 600) {
            return;
        }
        static constexpr std::array<const char*, Count> names = {
            "RtCaptureDraw (all)", "  palette hash",       "  index range",
            "  instance placements", "  PrepareDraw",
            "cache OnFrameStart",  "accel OnFrameStart",
        };
        std::printf("RT cpu: GPU thread time of the RT hooks over %llu frames:\n",
                    static_cast<unsigned long long>(frames));
        for (u32 i = 0; i < Count; ++i) {
            std::printf("  %7.3f ms/frame %8.1f calls/frame worst %6.2f  %s\n",
                        double(total_ns[i]) / 1e6 / double(frames),
                        double(calls[i]) / double(frames), double(worst_ns[i]) / 1e6, names[i]);
        }
        std::printf("  longest GPU-thread frame %.1f ms: capture %.2f, cache %.2f, accel %.2f "
                    "ms of it in the hooks\n",
                    worst_wall, double(worst_wall_stages[CaptureDraw]) / 1e6,
                    double(worst_wall_stages[CacheFrameStart]) / 1e6,
                    double(worst_wall_stages[AccelFrameStart]) / 1e6);
        std::printf("  biggest conversion frame: %llu new captures (%llu threads), %llu re-checks "
                    "(%llu threads)\n",
                    static_cast<unsigned long long>(worst_conversion[0]),
                    static_cast<unsigned long long>(worst_conversion[1]),
                    static_cast<unsigned long long>(worst_conversion[2]),
                    static_cast<unsigned long long>(worst_conversion[3]));
        total_ns = {};
        calls = {};
        worst_ns = {};
        worst_wall = 0.0;
        worst_wall_stages = {};
        worst_conversion = {};
        frames = 0;
    }

private:
    std::array<u64, Count> total_ns{};
    std::array<u64, Count> frame_ns{};
    std::array<u64, Count> worst_ns{};
    std::array<u64, Count> worst_wall_stages{};
    std::array<u64, Count> calls{};
    std::array<u64, 4> conversion{}, worst_conversion{};
    std::chrono::steady_clock::time_point last_frame{};
    double worst_wall = 0.0;
    u64 frames = 0;
};

class RtCpuScope {
public:
    explicit RtCpuScope(RtCpuProfile::Stage stage_) : stage{stage_} {
        if (RtCpuProfile::Get().Enabled()) {
            start = std::chrono::steady_clock::now();
            active = true;
        }
    }
    ~RtCpuScope() {
        if (active) {
            RtCpuProfile::Get().Add(stage, u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now() - start)
                                                   .count()));
        }
    }
    RtCpuScope(const RtCpuScope&) = delete;
    RtCpuScope& operator=(const RtCpuScope&) = delete;

private:
    RtCpuProfile::Stage stage;
    std::chrono::steady_clock::time_point start{};
    bool active = false;
};

/// GPU: the work recorded while a scope is alive is charged to its label; the label open before
/// it resumes afterwards. Also its hang breadcrumbs (RtBreadcrumbs), with or without profiling.
class RtProfileScope {
public:
    explicit RtProfileScope(const char* label) : profiler{GpuProfiler::Get()} {
        if (auto* crumbs = RtBreadcrumbs::Get()) {
            crumb = crumbs->Begin(label);
        }
        if (!profiler) {
            return;
        }
        previous = profiler->Current();
        profiler->Mark(0x5254'0000'0000'0000ull ^ std::hash<std::string_view>{}(label),
                       [label] { return std::string{label}; });
    }
    ~RtProfileScope() {
        if (profiler && previous) {
            profiler->Resume(previous);
        }
        if (auto* crumbs = RtBreadcrumbs::Get()) {
            crumbs->End(crumb);
        }
    }
    RtProfileScope(const RtProfileScope&) = delete;
    RtProfileScope& operator=(const RtProfileScope&) = delete;

private:
    GpuProfiler* profiler;
    u64 previous = 0;
    RtBreadcrumbs::Token crumb{};
};

} // namespace Vulkan
