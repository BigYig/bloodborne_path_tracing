// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the process's own memory, for the memory lines in the log.
#include "bbport_process_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace BbProcessMemory {

Usage Get() {
    Usage usage{};
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                sizeof(counters))) {
        usage.private_bytes = counters.PrivateUsage;
        usage.working_set = counters.WorkingSetSize;
    }
#else
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        unsigned long long size = 0, resident = 0;
        if (std::fscanf(f, "%llu %llu", &size, &resident) == 2) {
            const unsigned long long page = static_cast<unsigned long long>(sysconf(_SC_PAGESIZE));
            usage.private_bytes = size * page;
            usage.working_set = resident * page;
        }
        std::fclose(f);
    }
#endif
    return usage;
}

void Watch() {
#ifdef _WIN32
    using Clock = std::chrono::steady_clock;
    struct Block {
        std::uint64_t committed = 0;
        DWORD type = 0, protect = 0;
    };
    constexpr std::uint64_t Grown = 1536ull << 20; // growth that triggers a report
    constexpr unsigned MostReports = 24;
    constexpr std::size_t MostListed = 14;
    static Clock::time_point looked{}, walked{};
    static std::unordered_map<std::uintptr_t, Block> before; // by allocation base
    static std::uint64_t before_private = 0;
    static unsigned reports = 0;

    const Clock::time_point now = Clock::now();
    if (now - looked < std::chrono::seconds(5)) {
        return;
    }
    looked = now;
    const Usage usage = Get();
    const bool first = before_private == 0;
    if (!first && (usage.private_bytes < before_private + Grown || reports >= MostReports)) {
        return;
    }

    // Sum every committed region by the allocation it belongs to.
    std::unordered_map<std::uintptr_t, Block> blocks;
    std::uint64_t by_kind[3] = {}; // private, mapped, image
    MEMORY_BASIC_INFORMATION info;
    for (std::uintptr_t at = 0; VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) ==
                                sizeof(info);) {
        if (info.State == MEM_COMMIT) {
            Block& block = blocks[reinterpret_cast<std::uintptr_t>(info.AllocationBase)];
            block.committed += info.RegionSize;
            block.type = info.Type;
            block.protect |= info.Protect;
            by_kind[info.Type == MEM_PRIVATE ? 0 : info.Type == MEM_MAPPED ? 1 : 2] +=
                info.RegionSize;
        }
        const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(info.BaseAddress) +
                                    info.RegionSize;
        if (next <= at) {
            break;
        }
        at = next;
    }

    if (!first) {
        ++reports;
        struct Grew {
            std::uintptr_t base;
            std::uint64_t now, by;
            DWORD type, protect;
        };
        std::vector<Grew> grew;
        std::uint64_t small_sum = 0, large_sum = 0;
        unsigned small_count = 0;
        for (const auto& [base, block] : blocks) {
            const auto old = before.find(base);
            const std::uint64_t had = old == before.end() ? 0 : old->second.committed;
            if (block.committed <= had) {
                continue;
            }
            const std::uint64_t by = block.committed - had;
            if (by >= (16ull << 20)) {
                grew.push_back({base, block.committed, by, block.type, block.protect});
                large_sum += by;
            } else {
                small_sum += by;
                ++small_count;
            }
        }
        std::ranges::sort(grew, [](const Grew& a, const Grew& b) { return a.by > b.by; });
        std::printf("Memory: watch: committed %llu MiB, +%llu MiB in the %.0f s since the last "
                    "look (in RAM %llu MiB); by kind: private %llu, mapped %llu, image %llu MiB; "
                    "%zu allocations grew by 16 MiB or more (+%llu MiB in all), %u by less (+%llu "
                    "MiB)\n",
                    static_cast<unsigned long long>(usage.private_bytes >> 20),
                    static_cast<unsigned long long>((usage.private_bytes - before_private) >> 20),
                    std::chrono::duration<double>(now - walked).count(),
                    static_cast<unsigned long long>(usage.working_set >> 20),
                    static_cast<unsigned long long>(by_kind[0] >> 20),
                    static_cast<unsigned long long>(by_kind[1] >> 20),
                    static_cast<unsigned long long>(by_kind[2] >> 20), grew.size(),
                    static_cast<unsigned long long>(large_sum >> 20), small_count,
                    static_cast<unsigned long long>(small_sum >> 20));
        for (std::size_t i = 0; i < std::min(grew.size(), MostListed); ++i) {
            const Grew& g = grew[i];
            std::printf("Memory: watch:   at %012llx: %llu MiB committed (+%llu), %s, protection "
                        "%lx\n",
                        static_cast<unsigned long long>(g.base),
                        static_cast<unsigned long long>(g.now >> 20),
                        static_cast<unsigned long long>(g.by >> 20),
                        g.type == MEM_PRIVATE ? "private" : g.type == MEM_MAPPED ? "mapped" : "image",
                        static_cast<unsigned long>(g.protect));
        }
        std::fflush(stdout);
    }
    before = std::move(blocks);
    before_private = usage.private_bytes;
    walked = now;
#endif
}

} // namespace BbProcessMemory
