// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_sampler.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace BbSampler {

#ifdef _WIN32
namespace {

constexpr int MaxDepth = 24;
constexpr DWORD WindowMs = 10000;
constexpr unsigned MaxThreads = 4;
constexpr unsigned RingSize = 4096; ///< samples kept per thread (several seconds)
constexpr unsigned MaxHitchFiles = 400;

struct Sample {
    DWORD64 frames[MaxDepth];
    int depth;
    LONGLONG time; ///< QueryPerformanceCounter
};

struct Target {
    HANDLE handle = nullptr;
    const char* name = "";
    std::vector<Sample> ring;
    unsigned next = 0;
};

struct Hitch {
    unsigned long long frame;
    LONGLONG from, to;
};

std::array<Target, MaxThreads> targets;
std::atomic<unsigned> target_count{0};
std::mutex mutex; ///< registering threads and `hitches`; never held while a thread is suspended
std::vector<Hitch> hitches;
int mode = 0; ///< BB_SAMPLE: 1 = 10 s windows of the GPU thread and hitches, 2 = hitches only
bool running = false;

// Walks the suspended thread's stack. Nothing here may allocate or take a lock the target could
// hold (the heap lock): the target is stopped at an arbitrary point.
int Walk(CONTEXT context, DWORD64* out) {
    int depth = 0;
    while (depth < MaxDepth && context.Rip) {
        out[depth++] = context.Rip;
        DWORD64 image_base = 0;
        auto* function = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (!function) {
            // A leaf without unwind data: the return address is on top of the stack.
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, function, &context,
                         &handler_data, &establisher, nullptr);
    }
    return depth;
}

using Counts = std::unordered_map<DWORD64, unsigned>;

void Count(const Sample& sample, Counts& self, Counts& total) {
    ++self[sample.frames[0]];
    // A recursive frame counts once per sample.
    for (int d = 0; d < sample.depth; ++d) {
        bool seen = false;
        for (int e = 0; e < d && !seen; ++e) {
            seen = sample.frames[e] == sample.frames[d];
        }
        if (!seen) {
            ++total[sample.frames[d]];
        }
    }
}

void WriteThread(FILE* file, const char* name, unsigned samples, const Counts& self,
                 const Counts& total) {
    const auto exe = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    const auto print = [&](const char* kind, const Counts& counts) {
        for (const auto& [address, count] : counts) {
            HMODULE module = nullptr;
            char module_name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(address), &module)) {
                char full[MAX_PATH];
                if (GetModuleFileNameA(module, full, sizeof(full))) {
                    const char* slash = std::strrchr(full, '\\');
                    std::snprintf(module_name, sizeof(module_name), "%s", slash ? slash + 1 : full);
                }
            }
            const auto base = module ? reinterpret_cast<DWORD64>(module) : exe;
            std::fprintf(file, "%s %u %s+0x%llx\n", kind, count, module_name,
                         static_cast<unsigned long long>(address - base));
        }
    };
    std::fprintf(file, "thread %s samples %u\n", name, samples);
    print("self", self);
    print("total", total);
}

void WriteWindow(const Target& target, int window, const std::vector<Sample>& samples,
                 unsigned count) {
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "out/sample-%d.txt", window);
    FILE* file = std::fopen(path, "w");
    if (!file) {
        return;
    }
    Counts self, total;
    for (unsigned i = 0; i < count; ++i) {
        Count(samples[i], self, total);
    }
    WriteThread(file, target.name, count, self, total);
    std::fclose(file);
    std::printf("Sampler: %u samples of the %s thread in out/sample-%d.txt\n", count, target.name,
                window);
}

// Every sampled thread's stacks between the two frame starts of a late frame.
void WriteHitch(const Hitch& hitch, unsigned threads) {
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "out/hitch-%llu.txt", hitch.frame);
    FILE* file = std::fopen(path, "w");
    if (!file) {
        return;
    }
    for (unsigned t = 0; t < threads; ++t) {
        const auto& target = targets[t];
        Counts self, total;
        unsigned count = 0;
        for (const auto& sample : target.ring) {
            if (sample.depth > 0 && sample.time >= hitch.from && sample.time <= hitch.to) {
                Count(sample, self, total);
                ++count;
            }
        }
        WriteThread(file, target.name, count, self, total);
    }
    std::fclose(file);
}

void Run() {
    timeBeginPeriod(1);
    std::vector<Sample> window_samples(mode == 1 ? WindowMs * 2 : 0);
    unsigned window_count = 0, hitch_files = 0;
    int window = 0;
    DWORD window_start = GetTickCount();
    std::vector<Hitch> todo;
    for (;;) {
        Sleep(1);
        const unsigned threads = target_count.load(std::memory_order_acquire);
        // The 10 s windows cover the GPU thread (the first thread until it registers).
        unsigned window_thread = 0;
        for (unsigned t = 0; t < threads; ++t) {
            if (std::strcmp(targets[t].name, "GPU") == 0) {
                window_thread = t;
            }
        }
        for (unsigned t = 0; t < threads; ++t) {
            auto& target = targets[t];
            if (SuspendThread(target.handle) == DWORD(-1)) {
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            auto& sample = target.ring[target.next];
            sample.depth = 0;
            if (GetThreadContext(target.handle, &context)) {
                sample.depth = Walk(context, sample.frames);
            }
            ResumeThread(target.handle);
            if (sample.depth > 0) {
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                sample.time = now.QuadPart;
                if (t == window_thread && window_count < window_samples.size()) {
                    window_samples[window_count++] = sample;
                }
                target.next = (target.next + 1) % RingSize;
            }
        }
        {
            std::scoped_lock lock{mutex};
            todo.swap(hitches);
        }
        for (const auto& hitch : todo) {
            if (hitch_files < MaxHitchFiles) {
                WriteHitch(hitch, threads);
                ++hitch_files;
            }
        }
        todo.clear();
        if (mode == 1 && threads && GetTickCount() - window_start >= WindowMs) {
            WriteWindow(targets[window_thread], window++, window_samples, window_count);
            window_count = 0;
            window_start = GetTickCount();
        }
    }
}

} // namespace

void StartForCurrentThread(const char* name) {
    thread_local bool registered = false;
    if (registered) {
        return;
    }
    registered = true;
    std::scoped_lock lock{mutex};
    if (!running && mode == 0) {
        const char* env = std::getenv("BB_SAMPLE");
        mode = env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : -1;
    }
    const unsigned index = target_count.load(std::memory_order_relaxed);
    if (mode <= 0 || index >= MaxThreads) {
        return;
    }
    HANDLE handle = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        return;
    }
    targets[index].handle = handle;
    targets[index].name = name;
    targets[index].ring.assign(RingSize, Sample{});
    target_count.store(index + 1, std::memory_order_release);
    std::printf("Sampler: sampling the %s thread every 1 ms\n", name);
    if (!running) {
        running = true;
        std::thread{Run}.detach();
    }
}

void NoteHitch(unsigned long long frame, double ms) {
    if (target_count.load(std::memory_order_relaxed) == 0) {
        return;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const auto span = static_cast<LONGLONG>(ms * 1e-3 * double(frequency.QuadPart));
    std::scoped_lock lock{mutex};
    hitches.push_back({frame, now.QuadPart - span, now.QuadPart});
}
#else
void StartForCurrentThread(const char*) {}
void NoteHitch(unsigned long long, double) {}
#endif

} // namespace BbSampler
