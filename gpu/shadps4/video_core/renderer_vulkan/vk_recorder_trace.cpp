// bbport: see vk_recorder_trace.h.
#include <cstdio>
#include <cstring>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif

#include "video_core/renderer_vulkan/vk_recorder_trace.h"

namespace Vulkan::RecorderTrace {

Ring ring;
std::atomic<std::uint32_t> stage_b_tid{0};
std::atomic<IdleFn> pipe_idle_fn{nullptr};
std::atomic<const void*> pipe_context{nullptr};
std::atomic<std::uint32_t> direct_holder_tid{0};

namespace {

constexpr std::uint32_t MaxReports = 24;

struct Pass {
    std::atomic<int> depth{0};
    std::atomic<std::uint64_t> begins{0};
    std::atomic<std::uint64_t> ends{0};
    std::uint32_t begin_tid = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t layers = 0;
    std::uint32_t colors = 0;
    bool has_depth = false;
    bool has_stencil = false;
    std::array<std::uint64_t, 9> views{}; // 8 colour, then depth
    std::array<std::uint32_t, 9> layouts{};
    std::array<std::uint32_t, 9> load_ops{};
};
Pass pass;
std::atomic<std::uint32_t> pass_reports{0};
std::atomic<std::uint32_t> in_flight_reports{0};
std::atomic<std::uint32_t> commit_reports{0};

std::uint64_t Handle(vk::ImageView view) {
    return reinterpret_cast<std::uint64_t>(static_cast<VkImageView>(view));
}

/// The thread's description (SetCurrentThreadName), "?" when it has none or is gone.
std::string ThreadName(std::uint32_t tid) {
#ifdef _WIN32
    using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static const auto get_description = reinterpret_cast<GetDescription>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription"));
    if (!get_description) {
        return "?";
    }
    HANDLE handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!handle) {
        return "?";
    }
    std::string name = "?";
    PWSTR description = nullptr;
    if (SUCCEEDED(get_description(handle, &description)) && description) {
        name.clear();
        for (const wchar_t* p = description; *p; ++p) {
            name.push_back(*p < 128 ? static_cast<char>(*p) : '?');
        }
        LocalFree(description);
        if (name.empty()) {
            name = "?";
        }
    }
    CloseHandle(handle);
    return name;
#else
    return "?";
#endif
}

std::string Thread(std::uint32_t tid) {
    return std::to_string(tid) + " (" + ThreadName(tid) + ")";
}

/// The caller's stack as module+offset return addresses (llvm-symbolizer resolves them).
void PrintBacktrace() {
#ifdef _WIN32
    void* frames[32];
    const USHORT count = CaptureStackBackTrace(1, 32, frames, nullptr);
    std::string line = "Recorder trace:   stack:";
    for (USHORT i = 0; i < count; ++i) {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        const auto address = reinterpret_cast<std::uintptr_t>(frames[i]);
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(address), &module) &&
            module) {
            GetModuleFileNameA(module, name, sizeof(name));
            const char* base = std::strrchr(name, '\\');
            char buffer[MAX_PATH + 32];
            std::snprintf(buffer, sizeof(buffer), " %s+0x%llx", base ? base + 1 : name,
                          static_cast<unsigned long long>(
                              address - reinterpret_cast<std::uintptr_t>(module)));
            line += buffer;
        } else {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), " %p", frames[i]);
            line += buffer;
        }
    }
    std::fprintf(stderr, "%s\n", line.c_str());
#endif
}

} // namespace

void ReportWhileInFlight(const char* what, std::uint32_t thread) {
    if (in_flight_reports.fetch_add(1, std::memory_order_relaxed) >= MaxReports) {
        return;
    }
    std::fprintf(stderr,
                 "Recorder trace: thread %s records while the draw pipe has packets in flight "
                 "(stage B is thread %s, direct holder %u): %s\n",
                 Thread(thread).c_str(), Thread(stage_b_tid.load()).c_str(),
                 direct_holder_tid.load(), what);
    PrintBacktrace();
}

void ReportCommitWhileDirect(std::uint32_t holder) {
    if (commit_reports.fetch_add(1, std::memory_order_relaxed) >= MaxReports) {
        return;
    }
    std::fprintf(stderr,
                 "Recorder trace: thread %s commits a draw-pipe packet while thread %s holds the "
                 "command buffer directly\n",
                 Thread(CurrentThreadId()).c_str(), Thread(holder).c_str());
    PrintBacktrace();
}

void BeginPass(const vk::RenderingInfo& info) {
    const std::uint32_t me = CurrentThreadId();
    const int depth = pass.depth.load(std::memory_order_relaxed);
    if (depth != 0 && pass_reports.fetch_add(1, std::memory_order_relaxed) < MaxReports) {
        std::fprintf(stderr,
                     "Recorder trace: beginRendering on thread %s while a pass is open (depth %d, "
                     "begun on thread %u, %ux%u)\n",
                     Thread(me).c_str(), depth, pass.begin_tid, pass.width, pass.height);
    }
    pass.begin_tid = me;
    pass.width = info.renderArea.extent.width;
    pass.height = info.renderArea.extent.height;
    pass.layers = info.layerCount;
    pass.colors = info.colorAttachmentCount;
    pass.has_depth = info.pDepthAttachment != nullptr;
    pass.has_stencil = info.pStencilAttachment != nullptr;
    pass.views.fill(0);
    pass.layouts.fill(0);
    pass.load_ops.fill(0);
    for (std::uint32_t i = 0; i < info.colorAttachmentCount && i < 8; ++i) {
        const auto& a = info.pColorAttachments[i];
        pass.views[i] = Handle(a.imageView);
        pass.layouts[i] = static_cast<std::uint32_t>(a.imageLayout);
        pass.load_ops[i] = static_cast<std::uint32_t>(a.loadOp);
    }
    if (info.pDepthAttachment) {
        pass.views[8] = Handle(info.pDepthAttachment->imageView);
        pass.layouts[8] = static_cast<std::uint32_t>(info.pDepthAttachment->imageLayout);
        pass.load_ops[8] = static_cast<std::uint32_t>(info.pDepthAttachment->loadOp);
    } else if (info.pStencilAttachment) {
        pass.views[8] = Handle(info.pStencilAttachment->imageView);
        pass.layouts[8] = static_cast<std::uint32_t>(info.pStencilAttachment->imageLayout);
    }
    pass.depth.store(1, std::memory_order_relaxed);
    pass.begins.fetch_add(1, std::memory_order_relaxed);
}

void EndPass() {
    const std::uint32_t me = CurrentThreadId();
    const int depth = pass.depth.load(std::memory_order_relaxed);
    if (depth != 1 && pass_reports.fetch_add(1, std::memory_order_relaxed) < MaxReports) {
        std::fprintf(stderr,
                     "Recorder trace: endRendering on thread %s with no pass open (depth %d)\n",
                     Thread(me).c_str(), depth);
    }
    if (depth == 1 && pass.begin_tid != me &&
        pass_reports.fetch_add(1, std::memory_order_relaxed) < MaxReports) {
        std::fprintf(stderr,
                     "Recorder trace: a pass begun on thread %s ends on thread %s (%ux%u)\n",
                     Thread(pass.begin_tid).c_str(), Thread(me).c_str(), pass.width,
                     pass.height);
    }
    pass.depth.store(0, std::memory_order_relaxed);
    pass.ends.fetch_add(1, std::memory_order_relaxed);
}

void Dump() {
    const std::uint32_t me = CurrentThreadId();
    std::fprintf(stderr,
                 "Recorder trace: faulting thread %s; stage B thread %s, draw pipe %s, direct "
                 "holder %u; reports: %u pass, %u in flight, %u commit\n",
                 Thread(me).c_str(), Thread(stage_b_tid.load()).c_str(),
                 PipeIdle() ? "idle" : "packets in flight", direct_holder_tid.load(),
                 pass_reports.load(), in_flight_reports.load(), commit_reports.load());
    std::fprintf(stderr,
                 "Recorder trace: pass depth %d (%llu begun, %llu ended); last pass %ux%u, %u "
                 "layers, begun on thread %u\n",
                 pass.depth.load(std::memory_order_relaxed),
                 static_cast<unsigned long long>(pass.begins.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(pass.ends.load(std::memory_order_relaxed)),
                 pass.width, pass.height, pass.layers, pass.begin_tid);
    for (std::uint32_t i = 0; i < pass.colors && i < 8; ++i) {
        std::fprintf(stderr, "Recorder trace:   colour %u: view %#llx layout %u load %u\n", i,
                     static_cast<unsigned long long>(pass.views[i]), pass.layouts[i],
                     pass.load_ops[i]);
    }
    if (pass.has_depth || pass.has_stencil) {
        std::fprintf(stderr, "Recorder trace:   depth%s: view %#llx layout %u load %u\n",
                     pass.has_stencil ? "+stencil" : "",
                     static_cast<unsigned long long>(pass.views[8]), pass.layouts[8],
                     pass.load_ops[8]);
    }
    const std::uint32_t next = ring.next.load(std::memory_order_relaxed);
    const std::uint32_t count = next < RingSize ? next : RingSize;
    // The threads in the ring, named once.
    std::array<std::uint32_t, RingSize> seen{};
    std::uint32_t num_seen = 0;
    for (std::uint32_t n = 0; n < count; ++n) {
        const std::uint32_t tid = ring.tid[(next - count + n) % RingSize];
        bool known = false;
        for (std::uint32_t s = 0; s < num_seen; ++s) {
            known |= seen[s] == tid;
        }
        if (!known) {
            seen[num_seen++] = tid;
        }
    }
    for (std::uint32_t s = 0; s < num_seen; ++s) {
        std::fprintf(stderr, "Recorder trace: thread %s\n", Thread(seen[s]).c_str());
    }
    std::fprintf(stderr, "Recorder trace: the last %u commands, oldest first:\n", count);
    const char* previous = nullptr;
    std::uint32_t previous_tid = 0;
    std::uint32_t repeats = 0;
    const auto flush = [&] {
        if (previous) {
            std::fprintf(stderr, "Recorder trace:   [%u] x%u %s\n", previous_tid, repeats,
                         previous);
        }
    };
    for (std::uint32_t n = 0; n < count; ++n) {
        const std::uint32_t i = (next - count + n) % RingSize;
        const char* what = ring.what[i] ? ring.what[i] : "?";
        const std::uint32_t tid = ring.tid[i];
        if (what == previous && tid == previous_tid) {
            ++repeats;
            continue;
        }
        flush();
        previous = what;
        previous_tid = tid;
        repeats = 1;
    }
    flush();
    std::fflush(stderr);
}

} // namespace Vulkan::RecorderTrace
