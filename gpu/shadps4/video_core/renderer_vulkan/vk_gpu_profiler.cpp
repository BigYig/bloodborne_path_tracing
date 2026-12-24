// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("BB_GPU_PROFILE");
    if (!env || (env[0] != '1' && env[0] != '2') || instance_ptr) {
        return;
    }
    instance_ptr = new GpuProfiler(instance, scheduler);
    instance_ptr->list_all = env[0] == '2';
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_)
    : device{instance.GetDevice()}, scheduler{scheduler_} {
    const vk::QueryPoolCreateInfo info = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = NumSlices * SliceQueries,
    };
    pool = Check<"create timestamp query pool">(device.createQueryPoolUnique(info));
    device.resetQueryPool(*pool, 0, NumSlices * SliceQueries);
    period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns)\n", period_ns);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    if (used[slice] + 1 >= SliceQueries) {
        return; // the frame's slice is full: the rest of the frame goes to the last label
    }
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    scheduler.EndRendering();
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    current = key;
    scheduler.Record([pool = *pool, query](vk::CommandBuffer cmdbuf) {
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, query);
    });
}

void GpuProfiler::BeginFrame() {
    // Close the frame: one more timestamp without a label.
    if (used[slice] > 0 && used[slice] < SliceQueries) {
        scheduler.EndRendering();
        const u32 query = slice * SliceQueries + used[slice]++;
        scheduler.Record([pool = *pool, query](vk::CommandBuffer cmdbuf) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, query);
        });
        pending[slice] = true;
    }
    slice = (slice + 1) % NumSlices;
    // The oldest slice: its frame was submitted four frames ago.
    if (pending[slice]) {
        Collect(slice);
    }
    if (used[slice]) {
        device.resetQueryPool(*pool, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    frame_ids[slice] = BbStats::gpu_frames.load(std::memory_order_relaxed) + 1;
    Print();
}

void GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // Four frames on this is complete unless the GPU lags that far: then wait for it.
    const auto result = device.getQueryPoolResults(
        *pool, which * SliceQueries, count, count * sizeof(u64), stamps.data(), sizeof(u64),
        vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
    if (result != vk::Result::eSuccess) {
        return;
    }
    // Worst frames too: the jitter is in single frames, the averages hide it.
    std::unordered_map<u64, double> this_frame;
    double frame_ms = 0;
    for (u32 i = 0; i + 1 < count; ++i) {
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
        this_frame[keys[which][i]] += ms;
        frame_ms += ms;
    }
    for (const auto& [key, ms] : this_frame) {
        auto& total = totals[key];
        total.worst = std::max(total.worst, ms);
    }
    worst_frame = std::max(worst_frame, frame_ms);
    // A frame far over the usual: its largest labels, to set beside the `RT hitch` lines.
    const bool slow = typical_frame > 0 && frame_ms > typical_frame * 1.5 + 6.0;
    if (slow && slow_logged < 2000) {
        ++slow_logged;
        std::vector<std::pair<u64, double>> sorted(this_frame.begin(), this_frame.end());
        std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string line;
        for (size_t i = 0; i < sorted.size() && i < 6; ++i) {
            char part[160];
            std::snprintf(part, sizeof(part), "; %.1f %.60s", sorted[i].second,
                          described[sorted[i].first].c_str());
            line += part;
        }
        std::printf("GPU slow frame: GPU frame %llu took %.1f ms on the GPU (typical %.1f)%s\n",
                    static_cast<unsigned long long>(frame_ids[which]), frame_ms, typical_frame,
                    line.c_str());
    } else if (!slow) {
        typical_frame =
            typical_frame > 0 ? typical_frame + (frame_ms - typical_frame) / 64.0 : frame_ms;
    }
    ++frames;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5) || frames == 0) {
        return;
    }
    window = now;
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
    }
    std::printf("GPU profile: %.2f ms/frame over %llu frames (worst frame %.1f ms), %zu labels\n",
                sum / frames, static_cast<unsigned long long>(frames), worst_frame,
                sorted.size());
    for (size_t i = 0; i < sorted.size(); ++i) {
        const auto& [key, total] = sorted[i];
        if (i >= 30 && !list_all && !described[key].starts_with("RT ")) {
            continue;
        }
        std::printf("  %6.3f ms/frame %5.1f/frame worst %6.2f  %s\n", total.ms / frames,
                    double(total.segments) / frames, total.worst, described[key].c_str());
    }
    totals.clear();
    frames = 0;
    worst_frame = 0;
}

} // namespace Vulkan
