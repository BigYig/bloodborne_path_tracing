// bbport: breadcrumbs for Vulkan command recording, printed by the fault handler
// (bbgpu_dump_guest_writes): the last commands recorded on any thread, the render pass seen by
// the recorded begin/endRendering, and the threads involved. They help diagnose an intermittent
// driver fault inside vkCmdEndRendering / vkCmdBeginRendering on bb:VkRecorder (a null read at
// a fixed offset), whose cause the stack alone does not show.
//
// The rule it checks (docs/parallel_gpu.md, "Two-stage draw pipeline"): while the draw pipe
// has packets in flight, only stage B (bb:DrawRec) records; stage A drains it first. A thread
// other than stage B using the scheduler while packets are in flight, or a packet committed
// while a thread holds the command buffer directly (CommandBuffer()), is reported.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#ifdef _WIN32
#include <intrin.h>
#else
#include <unistd.h>
#endif

#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::RecorderTrace {

inline std::uint32_t CurrentThreadId() {
#ifdef _WIN32
    return __readgsdword(0x48); // TEB->ClientId.UniqueThread, what GetCurrentThreadId reads
#else
    return static_cast<std::uint32_t>(gettid());
#endif
}

constexpr std::uint32_t RingSize = 64;
struct Ring {
    std::array<const char*, RingSize> what{};
    std::array<std::uint32_t, RingSize> tid{};
    std::atomic<std::uint32_t> next{0};
};
extern Ring ring;

/// One command as it goes into the command buffer (its closure's type), on whichever thread.
inline void Note(const char* what) {
    const std::uint32_t i = ring.next.fetch_add(1, std::memory_order_relaxed) % RingSize;
    ring.what[i] = what;
    ring.tid[i] = CurrentThreadId();
}

/// The draw pipe registers itself: its stage B thread and whether packets are in flight.
using IdleFn = bool (*)(const void* pipe);
extern std::atomic<std::uint32_t> stage_b_tid;
extern std::atomic<IdleFn> pipe_idle_fn;
extern std::atomic<const void*> pipe_context;
inline bool PipeIdle() {
    const IdleFn fn = pipe_idle_fn.load(std::memory_order_acquire);
    return !fn || fn(pipe_context.load(std::memory_order_acquire));
}

/// The thread that took the command buffer for direct recording (0: none, deferral resumed).
extern std::atomic<std::uint32_t> direct_holder_tid;

/// A thread other than stage B records (`what`) while the draw pipe has packets in flight.
void ReportWhileInFlight(const char* what, std::uint32_t thread);
/// Stage A committed a packet while `holder` records directly into the command buffer.
void ReportCommitWhileDirect(std::uint32_t holder);

/// The scheduler's beginRendering / endRendering as they are recorded: nesting, threads, and
/// the attachments of the last pass (printed by Dump).
void BeginPass(const vk::RenderingInfo& info);
void EndPass();

/// Printed by the fault handler, on the faulting thread.
void Dump();

} // namespace Vulkan::RecorderTrace
