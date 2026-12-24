// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_breadcrumbs.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <cstdlib>
#include <cstring>
#include <tuple>

#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void RtBreadcrumbs::Init(const Instance& instance, Scheduler& scheduler) {
    if (instance.IsDeviceFaultSupported()) {
        fault_instance = &instance;
    }
    Instance::detailed_fault_report = &ReportDeviceFault;
    if (current || !instance.IsBufferMarkerSupported()) {
        return;
    }
    const char* env = std::getenv("BB_RT_BREADCRUMBS");
    if (env && std::strcmp(env, "0") == 0) {
        return;
    }
    auto buffer = RtBuffer::Create(instance, Slots * 2 * sizeof(u32),
                                   vk::BufferUsageFlagBits::eTransferDst,
                                   RtBuffer::Memory::Readback);
    if (!buffer) {
        return;
    }
    std::memset(buffer->mapped, 0, Slots * 2 * sizeof(u32));
    current = new RtBreadcrumbs(scheduler, std::move(buffer));
    std::printf("RT breadcrumbs: on (GPU stalls print the RT work in flight)\n");
}

RtBreadcrumbs::RtBreadcrumbs(Scheduler& scheduler_, std::unique_ptr<RtBuffer> buffer_)
    : scheduler{scheduler_}, buffer{std::move(buffer_)} {}

RtBreadcrumbs::~RtBreadcrumbs() = default;

RtBreadcrumbs::Token RtBreadcrumbs::Begin(const char* label) {
    std::scoped_lock lock{mutex};
    u32 slot = 0;
    while (slot < labels.size() && std::strcmp(labels[slot], label) != 0) {
        ++slot;
    }
    if (slot == labels.size()) {
        if (labels.size() >= Slots) {
            return {};
        }
        labels.push_back(label);
    }
    const Token token{slot, ++sequence};
    const vk::Buffer target = buffer->buffer;
    scheduler.Record([target, token](vk::CommandBuffer cmd) {
        cmd.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, target,
                                 vk::DeviceSize(token.slot) * 8, token.sequence);
    });
    return token;
}

void RtBreadcrumbs::End(Token token) {
    if (token.slot == ~0u) {
        return;
    }
    const vk::Buffer target = buffer->buffer;
    scheduler.Record([target, token](vk::CommandBuffer cmd) {
        cmd.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eBottomOfPipe, target,
                                 vk::DeviceSize(token.slot) * 8 + 4, token.sequence);
    });
}

void RtBreadcrumbs::ReportStall(u64 tick, u64 gpu_tick, double seconds) {
    auto* self = current;
    std::printf("GPU stall: waited %.0f s for tick %llu, the GPU is at %llu\n", seconds,
                (unsigned long long)tick, (unsigned long long)gpu_tick);
    if (gpu_tick == ~0ull) {
        ReportDeviceFault(); // the timeline semaphore reads all ones once the device is lost
    }
    if (!self) {
        std::fflush(stdout);
        return;
    }
    std::scoped_lock lock{self->mutex};
    if (self->reported_tick == tick) {
        std::fflush(stdout);
        return;
    }
    self->reported_tick = tick;
    const auto* words = static_cast<const volatile u32*>(self->buffer->mapped);
    struct Row {
        const char* label;
        u32 started, finished;
    };
    std::vector<Row> rows;
    for (u32 slot = 0; slot < self->labels.size(); ++slot) {
        rows.push_back({self->labels[slot], words[2 * slot], words[2 * slot + 1]});
    }
    std::sort(rows.begin(), rows.end(),
              [](const Row& a, const Row& b) { return a.started > b.started; });
    std::printf("GPU stall: RT work by its last start (sequence %u recorded last); "
                "started > finished = in flight:\n",
                self->sequence);
    for (const auto& row : rows) {
        std::printf("  %-40s started %8u finished %8u%s\n", row.label, row.started,
                    row.finished, row.started != row.finished ? "  <- IN FLIGHT" : "");
    }
    std::fflush(stdout);
}

void RtBreadcrumbs::PrintInFlight() {
    auto* self = current;
    if (!self) {
        return;
    }
    std::scoped_lock lock{self->mutex};
    const auto* words = static_cast<const volatile u32*>(self->buffer->mapped);
    std::printf("GPU fault: RT work by its last start (sequence %u recorded last); started > "
                "finished = in flight:\n",
                self->sequence);
    std::vector<std::tuple<u32, u32, const char*>> rows;
    for (u32 slot = 0; slot < self->labels.size(); ++slot) {
        rows.emplace_back(words[2 * slot], words[2 * slot + 1], self->labels[slot]);
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return std::get<0>(a) > std::get<0>(b);
    });
    for (const auto& [started, finished, label] : rows) {
        std::printf("  %-40s started %8u finished %8u%s\n", label, started, finished,
                    started != finished ? "  <- IN FLIGHT" : "");
    }
    std::fflush(stdout);
}

void RtBreadcrumbs::ReportDeviceFault() {
    static std::atomic<bool> reported{false};
    if (reported.exchange(true)) {
        return;
    }
    if (!fault_instance) {
        std::printf("GPU fault: no report (VK_EXT_device_fault unavailable)\n");
        std::fflush(stdout);
        return;
    }
    const VkDevice device = fault_instance->GetDevice();
    VkDeviceFaultCountsEXT counts{.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    VkResult result = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceFaultInfoEXT(device, &counts,
                                                                            nullptr);
    if (result != VK_SUCCESS) {
        std::printf("GPU fault: no report (vkGetDeviceFaultInfoEXT %d)\n", int(result));
        std::fflush(stdout);
        return;
    }
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info{
        .sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT,
        .pAddressInfos = addresses.empty() ? nullptr : addresses.data(),
        .pVendorInfos = vendors.empty() ? nullptr : vendors.data(),
    };
    result = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceFaultInfoEXT(device, &counts, &info);
    std::printf("GPU fault (vkGetDeviceFaultInfoEXT %d): \"%s\", %u addresses, %u vendor "
                "records\n",
                int(result), info.description, counts.addressInfoCount, counts.vendorInfoCount);
    static constexpr const char* Kinds[] = {"none",          "read invalid",
                                            "write invalid", "execute invalid",
                                            "instruction pointer unknown",
                                            "instruction pointer invalid",
                                            "instruction pointer fault"};
    for (u32 i = 0; i < counts.addressInfoCount; ++i) {
        const auto& a = addresses[i];
        const u32 kind = u32(a.addressType);
        const u64 mask = a.addressPrecision > 1 ? ~(a.addressPrecision - 1) : ~0ull;
        std::printf("GPU fault: %s at 0x%llx (precision %llu: 0x%llx-0x%llx)\n",
                    kind < std::size(Kinds) ? Kinds[kind] : "?",
                    (unsigned long long)a.reportedAddress,
                    (unsigned long long)a.addressPrecision,
                    (unsigned long long)(a.reportedAddress & mask),
                    (unsigned long long)((a.reportedAddress & mask) +
                                         std::max<u64>(a.addressPrecision, 1) - 1));
        RtBuffer::DescribeAddress(a.reportedAddress & mask);
    }
    PrintInFlight();
    if (describe_refits) {
        describe_refits();
    }
    if (bounce_stats) {
        std::printf("GPU fault: bounce rays that gave up (over 256 candidates): %u, last custom "
                    "index %u geometry %u primitive %u\n",
                    bounce_stats[77], bounce_stats[78] & 0xffffffu, bounce_stats[78] >> 24,
                    bounce_stats[79]);
    }
    if (hang_words) {
        // Invocations that started and never finished (phase != 0xff), by pass and phase.
        static constexpr const char* Passes[] = {"?",          "bounce trace",
                                                 "radiance cache", "path trace",
                                                 "reflection cells", "reflection final"};
        static constexpr const char* Phases[] = {
            "?",           "started",           "FirstHit traversal", "after FirstHit",
            "Blocked traversal", "after Blocked", "LampLight lamp", "ShadowBlocked traversal",
            "after ShadowBlocked", "PathDirect lamp", "CacheFind", "after CacheFind",
            "SurfaceAlbedo", "RunProgram", "path bounce"};
        std::map<u32, u32> tally;
        std::vector<std::pair<u32, u32>> examples;
        for (u32 i = 0; i < (1u << 21); ++i) {
            const u32 w = hang_words[i];
            if (w == 0 || (w & 0xffu) == 0xffu) {
                continue;
            }
            ++tally[(w >> 24) << 8 | (w & 0xffu)];
            if (examples.size() < 24) {
                examples.push_back({i, w});
            }
        }
        std::printf("GPU fault: hang probe: %zu kinds of unfinished invocations\n", tally.size());
        for (const auto& [key, n] : tally) {
            const u32 pass = key >> 8, phase = key & 0xffu;
            std::printf("  %s, %s: %u invocations\n", pass < std::size(Passes) ? Passes[pass] : "?",
                        phase < std::size(Phases) ? Phases[phase] : "?", n);
        }
        for (const auto& [slot, w] : examples) {
            std::printf("  slot %u: pass %u phase %u iteration %u\n", slot, w >> 24, w & 0xffu,
                        (w >> 8) & 0xffffu);
        }
        // The stuck rays (FirstHit's), the first few, and what they cross.
        u32 described = 0;
        for (const auto& [slot, w] : examples) {
            if ((w & 0xffu) != 2u || described >= 4) {
                continue;
            }
            float r[7];
            for (u32 k = 0; k < 7; ++k) {
                const u32 bits = hang_words[(1u << 21) + slot * 8 + k];
                std::memcpy(&r[k], &bits, 4);
            }
            std::printf("GPU fault: stuck ray of slot %u: from (%.3f %.3f %.3f) along (%.3f %.3f "
                        "%.3f) up to %.2f m\n",
                        slot, r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
            if (describe_ray) {
                describe_ray(r, r + 3, r[6]);
            }
            ++described;
        }
    }
    for (u32 i = 0; i < counts.vendorInfoCount; ++i) {
        const auto& v = vendors[i];
        std::printf("GPU fault: vendor \"%s\" code 0x%llx data 0x%llx\n", v.description,
                    (unsigned long long)v.vendorFaultCode,
                    (unsigned long long)v.vendorFaultData);
    }
    std::fflush(stdout);
}

} // namespace Vulkan
