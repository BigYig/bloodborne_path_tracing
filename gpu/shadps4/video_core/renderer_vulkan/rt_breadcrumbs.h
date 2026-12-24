// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: GPU hang breadcrumbs (docs/RT_SHADOWS.md, "The walk back").
// Every RtProfileScope writes a marker (VK_AMD_buffer_marker) into host memory when its work
// starts (top of pipe) and when it is done (bottom of pipe). When a GPU wait stalls (Semaphore::
// Wait), ReportStall prints the labels whose work started and never finished. Off without the
// extension or with BB_RT_BREADCRUMBS=0.
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class Instance;
class Scheduler;
struct RtBuffer;

class RtBreadcrumbs {
public:
    /// The breadcrumbs, or null when off.
    static RtBreadcrumbs* Get() noexcept { return current; }
    static void Init(const Instance& instance, Scheduler& scheduler);

    struct Token {
        u32 slot = ~0u;
        u32 sequence = 0;
    };
    /// Records the start marker of `label`'s work (a string literal).
    Token Begin(const char* label);
    /// Records the end marker of the work recorded since Begin.
    void End(Token token);

    /// A GPU wait for `tick` has not finished after `seconds` (the GPU is at `gpu_tick`): prints
    /// the labels started and not finished, the latest first. Once per stalled tick.
    static void ReportStall(u64 tick, u64 gpu_tick, double seconds);

    /// The device is lost: prints what it faulted on (VK_EXT_device_fault: the fault's kind,
    /// the addresses with the RT buffers holding them, the vendor's records). Once.
    static void ReportDeviceFault();

private:
    RtBreadcrumbs(Scheduler& scheduler, std::unique_ptr<RtBuffer> buffer);
    ~RtBreadcrumbs();
    static constexpr u32 Slots = 128; ///< labels; two u32 each: started, finished sequence
    static inline RtBreadcrumbs* current = nullptr;
    static inline const Instance* fault_instance = nullptr;

public:
    /// RtBounce's stats (host memory): ReportDeviceFault prints its candidate flood probe.
    static inline const volatile u32* bounce_stats = nullptr;
    /// RtBounce's hang probe (BB_RT_HANG_PROBE), 2^21 words: pass << 24 | iteration << 8 | phase.
    static inline const volatile u32* hang_words = nullptr;
    /// RtAccel: lists the cache entries a stuck ray (origin, direction, t_max) crosses.
    static inline std::function<void(const float*, const float*, float)> describe_ray;
    /// RtAccel: prints the refit batches of the last frames, for a fault during a refit.
    static inline std::function<void()> describe_refits;
    /// Prints the labels whose work started and never finished (as ReportStall), if on.
    static void PrintInFlight();

    Scheduler& scheduler;
    std::unique_ptr<RtBuffer> buffer;
    std::mutex mutex;
    std::vector<const char*> labels;
    u32 sequence = 0;
    u64 reported_tick = 0;
};

} // namespace Vulkan
