// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_frame_capture.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>
#include <tuple>

#include <vk_mem_alloc.h>

#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_info.h"

namespace Vulkan {

namespace {

struct Target {
    VAddr address{};
    vk::Format format{};
    u32 width{}, height{};
    bool operator==(const Target&) const = default;
};

struct Entry {
    bool compute{};
    std::vector<Target> colors;
    Target depth;
    u32 draws{};
    u64 indices{};
    std::vector<u64> shaders; ///< vs/ps pairs (graphics) or cs (compute), first few
    std::vector<std::pair<Target, bool>> sampled; ///< textures (false) and storage images (true)
    std::string note;
    std::vector<std::string> buffers; ///< dumped constants, per draw
    std::vector<std::tuple<u64, u64, u32>> pairs; ///< every vs/ps pair with its draw count
};

struct PendingBuffer {
    u64 stage_hash{};
    u32 slot{};
    VAddr address{};
    u64 size{};
    std::vector<float> words; ///< first 1 KiB
};

// GPU thread only.
std::vector<Entry> entries;
std::vector<std::pair<Target, bool>> pending_sampled;
std::vector<PendingBuffer> pending_buffers;

std::string Format(const PendingBuffer& b, u64 max_words) {
    std::string out = std::format("  buffer stage {:016x} slot {} at {:#x} size {}:", b.stage_hash,
                                  b.slot, b.address, b.size);
    const u64 count = std::min<u64>(b.words.size(), max_words);
    for (u64 i = 0; i < count; ++i) {
        if (i % 8 == 0) {
            out += std::format("\n    [{:3}]", i);
        }
        out += std::format(" {:12.6g}", b.words[i]);
    }
    return out;
}

/// BB_CAPTURE_DRAWS_VS=<hex vs hash>[,<hash>...]: every draw with one of those vertex shaders
/// keeps the first 1 KiB of its buffers (for light passes, one quad per tile with its lights).
bool PerDrawVs(u64 vs_hash) {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> list;
        const char* env = std::getenv("BB_CAPTURE_DRAWS_VS");
        while (env && *env) {
            char* end = nullptr;
            const u64 hash = std::strtoull(env, &end, 16);
            if (end == env) {
                break;
            }
            list.push_back(hash);
            env = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    return vs_hash != 0 && std::ranges::find(hashes, vs_hash) != hashes.end();
}

/// The pixel reads of the frame being recorded (FrameCapture::NextPixel).
struct PixelRead {
    u32 pass, draw;
    u64 ps_hash;
    VAddr target;
    bool half16;
};
constexpr u32 MostPixelReads = 4096;
std::vector<PixelRead> pixel_reads;
VkBuffer pixel_buffer{};
VmaAllocation pixel_allocation{};
const void* pixel_mapped{};
VmaAllocator pixel_allocator{};
Scheduler* pixel_scheduler{};
u32 pixel_x{}, pixel_y{}, pixel_width{}, pixel_height{};

/// An unsigned float of B10G11R11: 5 bits of exponent over `mantissa_bits`.
float UnsignedFloat(u32 bits, u32 mantissa_bits) {
    const u32 exponent = bits >> mantissa_bits, mantissa = bits & ((1u << mantissa_bits) - 1);
    const float fraction = float(mantissa) / float(1u << mantissa_bits);
    if (exponent == 0) {
        return std::ldexp(fraction, -14);
    }
    if (exponent == 31) {
        return mantissa ? NAN : INFINITY;
    }
    return std::ldexp(1.0f + fraction, int(exponent) - 15);
}

float HalfFloat(u32 bits) {
    const u32 exponent = (bits >> 10) & 31, mantissa = bits & 0x3FF;
    const float sign = bits & 0x8000 ? -1.0f : 1.0f, fraction = float(mantissa) / 1024.0f;
    if (exponent == 0) {
        return sign * std::ldexp(fraction, -14);
    }
    if (exponent == 31) {
        return mantissa ? NAN : sign * INFINITY;
    }
    return sign * std::ldexp(1.0f + fraction, int(exponent) - 15);
}

/// Adds the pixel reads to the capture's file once the GPU has made them.
void WritePixels(const std::string& path) {
    if (pixel_reads.empty() || !pixel_scheduler) {
        return;
    }
    pixel_scheduler->DeferPriorityOperation(
        [reads = std::move(pixel_reads), buffer = pixel_buffer, allocation = pixel_allocation,
         mapped = pixel_mapped, allocator = pixel_allocator, x = pixel_x, y = pixel_y, path] {
            vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
            const auto* words = static_cast<const u32*>(mapped);
            if (FILE* f = std::fopen(path.c_str(), "a")) {
                std::fprintf(f, "\npixel (%u, %u) after each draw (draws that changed it, and each "
                                "run of draws' first and last):\n", x, y);
                float before[4]{};
                VAddr target = 0;
                for (size_t i = 0; i < reads.size(); ++i) {
                    const u32 v = words[2 * i], w = words[2 * i + 1];
                    float now[4] = {UnsignedFloat(v & 0x7FF, 6), UnsignedFloat((v >> 11) & 0x7FF, 6),
                                    UnsignedFloat(v >> 22, 5), 1.0f};
                    if (reads[i].half16) {
                        now[0] = HalfFloat(v & 0xFFFF);
                        now[1] = HalfFloat(v >> 16);
                        now[2] = HalfFloat(w & 0xFFFF);
                        now[3] = HalfFloat(w >> 16);
                    }
                    const bool first = reads[i].target != target;
                    const bool last = i + 1 == reads.size() || reads[i + 1].target != reads[i].target;
                    if (first) {
                        target = reads[i].target;
                        std::fill(std::begin(before), std::end(before), 0.0f);
                    }
                    const bool changed = now[0] != before[0] || now[1] != before[1] ||
                                         now[2] != before[2] || now[3] != before[3];
                    if (first || last || changed) {
                        std::fprintf(f, "  #%u draw %u ps %08llx target %#llx: (%.5f %.5f %.5f) "
                                        "alpha %.4f, added (%.5f %.5f %.5f)\n",
                                     reads[i].pass, reads[i].draw,
                                     static_cast<unsigned long long>(reads[i].ps_hash),
                                     static_cast<unsigned long long>(reads[i].target), now[0],
                                     now[1], now[2], now[3], now[0] - before[0],
                                     now[1] - before[1], now[2] - before[2]);
                    }
                    std::copy(std::begin(now), std::end(now), std::begin(before));
                }
                std::fclose(f);
            }
            vmaDestroyBuffer(allocator, buffer, allocation);
            std::printf("Frame capture: %zu pixel reads added to %s\n", reads.size(), path.c_str());
        });
    pixel_reads.clear();
    pixel_buffer = {};
}

void AddBuffers(Entry& entry, u64 vs_hash = 0, u64 ps_hash = 0, std::string_view detail = {}) {
    // Keeps the constants of every followed draw, else those of the first draws of each pass
    // (full-screen post-processing passes carry the camera matrices).
    if (PerDrawVs(vs_hash) && entry.draws <= 1024) {
        entry.buffers.push_back(
            std::format("  draw {} ps {:08x}{}", entry.draws - 1, ps_hash, detail));
        for (const auto& b : pending_buffers) {
            entry.buffers.push_back(Format(b, 256));
        }
    } else if (entry.draws <= 4) {
        for (const auto& b : pending_buffers) {
            entry.buffers.push_back(Format(b, 256));
        }
    }
    pending_buffers.clear();
}
bool pass_open = false;
u64 last_ps = 0; ///< the last recorded draw's fragment shader
std::mutex display_mutex;
std::vector<VAddr> display_buffers;
// bbport: read on every draw; the game registers a handful of display buffers once.
std::array<std::atomic<VAddr>, 16> display_list{};
std::atomic<u32> display_count{0};

Target ToTarget(const VideoCore::ImageInfo& info) {
    return {info.guest_address, info.pixel_format, info.size.width, info.size.height};
}

std::string Describe(const Target& t) {
    if (!t.address) {
        return "-";
    }
    return std::format("{:#x} {} {}x{}", t.address, vk::to_string(t.format), t.width, t.height);
}

void AddSampled(Entry& entry) {
    for (const auto& s : pending_sampled) {
        if (entry.sampled.size() < 32 &&
            std::ranges::find(entry.sampled, s) == entry.sampled.end()) {
            entry.sampled.push_back(s);
        }
    }
    pending_sampled.clear();
}

void AddShader(Entry& entry, u64 hash) {
    if (entry.shaders.size() < 8 && std::ranges::find(entry.shaders, hash) == entry.shaders.end()) {
        entry.shaders.push_back(hash);
    }
}

void Write(VAddr presented) {
    const char* dir = std::getenv("BB_CAPTURE_DIR");
    const std::string path =
        std::format("{}/frame_{}.txt", dir ? dir : ".", static_cast<long long>(std::time(nullptr)));
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        std::printf("Frame capture: cannot write %s\n", path.c_str());
        return;
    }
    std::fprintf(f, "presented buffer %#llx\n", static_cast<unsigned long long>(presented));
    u32 index = 0;
    for (const auto& e : entries) {
        if (e.compute) {
            std::fprintf(f, "\n#%u COMPUTE dispatches %u, cs", index++, e.draws);
        } else {
            std::fprintf(f, "\n#%u PASS draws %u (indices %llu), vs/ps", index++, e.draws,
                         static_cast<unsigned long long>(e.indices));
        }
        for (const u64 h : e.shaders) {
            std::fprintf(f, " %016llx", static_cast<unsigned long long>(h));
        }
        std::fprintf(f, "\n");
        for (size_t i = 0; i < e.colors.size(); ++i) {
            std::fprintf(f, "  color%zu %s\n", i, Describe(e.colors[i]).c_str());
        }
        if (!e.compute) {
            std::fprintf(f, "  depth  %s\n", Describe(e.depth).c_str());
        }
        for (const auto& [t, storage] : e.sampled) {
            std::fprintf(f, "  %s %s\n", storage ? "writes " : "samples", Describe(t).c_str());
        }
        if (e.pairs.size() > 1) {
            auto pairs = e.pairs;
            std::ranges::sort(pairs, [](const auto& a, const auto& b) {
                return std::get<2>(a) > std::get<2>(b);
            });
            for (const auto& [vs, ps, n] : pairs) {
                std::fprintf(f, "  pair vs %08llx ps %08llx draws %u\n",
                             static_cast<unsigned long long>(vs),
                             static_cast<unsigned long long>(ps), n);
            }
        }
        if (!e.note.empty()) {
            std::fprintf(f, "  note: %s\n", e.note.c_str());
        }
        for (const auto& b : e.buffers) {
            std::fprintf(f, "%s\n", b.c_str());
        }
    }
    std::fclose(f);
    std::printf("Frame capture: %zu passes written to %s\n", entries.size(), path.c_str());
    WritePixels(path);
}

} // namespace

void FrameCapture::OnFlip(VAddr presented_address) {
    last_presented.store(presented_address, std::memory_order_relaxed);
    flips.fetch_add(1, std::memory_order_release);
#ifndef BB_PT_PUBLIC
    static const char* trigger = std::getenv("BB_CAPTURE_TRIGGER");
    if (trigger && state.load(std::memory_order_relaxed) == Idle &&
        std::filesystem::exists(trigger)) {
        std::error_code ec;
        std::filesystem::remove(trigger, ec);
        state.store(Armed, std::memory_order_release);
        std::printf("Frame capture: armed\n");
    }
#endif
}

void FrameCapture::Poll() {}

bool FrameCapture::IsDisplayBuffer(VAddr address) {
    const u32 count = display_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (display_list[i].load(std::memory_order_relaxed) == address) {
            return true;
        }
    }
    if (count < display_list.size()) {
        return false;
    }
    std::scoped_lock lk{display_mutex};
    return std::ranges::find(display_buffers, address) != display_buffers.end();
}

void FrameCapture::AddDisplayBuffer(VAddr address) {
    std::scoped_lock lk{display_mutex};
    if (std::ranges::find(display_buffers, address) == display_buffers.end()) {
        display_buffers.push_back(address);
        const u32 count = display_count.load(std::memory_order_relaxed);
        if (count < display_list.size()) {
            display_list[count].store(address, std::memory_order_relaxed);
            display_count.store(count + 1, std::memory_order_release);
        }
    }
}

void FrameCapture::BeginPass(const VideoCore::ImageInfo* const* colors, u32 num_colors,
                             const VideoCore::ImageInfo* depth) {
    std::vector<Target> targets;
    bool display = false;
    {
        std::scoped_lock lk{display_mutex};
        for (u32 i = 0; i < num_colors; ++i) {
            targets.push_back(colors[i] ? ToTarget(*colors[i]) : Target{});
            display |= colors[i] && std::ranges::find(display_buffers, colors[i]->guest_address) !=
                                        display_buffers.end();
        }
    }
    // Frame boundaries in the command stream: the pass that writes a display buffer.
    const bool new_pass = !(pass_open && !entries.empty() && !entries.back().compute &&
                            entries.back().colors == targets);
    if (display && new_pass) {
        if (state.load(std::memory_order_relaxed) == Recording) {
            Write(last_presented.load(std::memory_order_relaxed));
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            state.store(Idle, std::memory_order_release);
            return;
        }
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pass_open = false;
        state.store(Recording, std::memory_order_release);
    }
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    const Target d = depth ? ToTarget(*depth) : Target{};
    if (pass_open && !entries.empty() && !entries.back().compute &&
        entries.back().colors == targets && entries.back().depth == d) {
        return;
    }
    entries.push_back({.compute = false, .colors = std::move(targets), .depth = d});
    pass_open = true;
}

bool FrameCapture::PerDraw(u64 vs_hash) {
    return PerDrawVs(vs_hash);
}

std::optional<FrameCapture::PixelSlot> FrameCapture::NextPixel(const Instance& instance,
                                                               Scheduler& scheduler, VAddr target,
                                                               u32 x, u32 y, u32 width, u32 height,
                                                               bool half16) {
    if (state.load(std::memory_order_relaxed) != Recording || entries.empty() ||
        entries.back().compute || pixel_reads.size() >= MostPixelReads ||
        (pixel_buffer ? width != pixel_width || height != pixel_height : half16)) {
        return std::nullopt;
    }
    if (!pixel_buffer) {
        const VkBufferCreateInfo buffer_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = MostPixelReads * 8,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        };
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &pixel_buffer,
                            &pixel_allocation, &info) != VK_SUCCESS) {
            pixel_buffer = {};
            return std::nullopt;
        }
        pixel_mapped = info.pMappedData;
        pixel_allocator = instance.GetAllocator();
        pixel_scheduler = &scheduler;
        pixel_x = x;
        pixel_y = y;
        pixel_width = width;
        pixel_height = height;
    }
    const auto& e = entries.back();
    const u64 offset = pixel_reads.size() * 8;
    pixel_reads.push_back({u32(entries.size() - 1), e.draws - 1, last_ps, target, half16});
    return PixelSlot{vk::Buffer{pixel_buffer}, offset};
}

void FrameCapture::Draw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 num_instances,
                        std::string_view detail) {
    if (state.load(std::memory_order_relaxed) != Recording || entries.empty() ||
        entries.back().compute) {
        return;
    }
    auto& e = entries.back();
    ++e.draws;
    e.indices += u64(num_indices) * std::max(num_instances, 1u);
    AddShader(e, vs_hash);
    AddShader(e, ps_hash);
    const auto pair = std::ranges::find_if(e.pairs, [&](const auto& p) {
        return std::get<0>(p) == vs_hash && std::get<1>(p) == ps_hash;
    });
    if (pair != e.pairs.end()) {
        ++std::get<2>(*pair);
    } else if (e.pairs.size() < 128) {
        e.pairs.emplace_back(vs_hash, ps_hash, 1u);
    }
    AddSampled(e);
    AddBuffers(e, vs_hash, ps_hash, detail);
    last_ps = ps_hash;
}

void FrameCapture::Dispatch(u64 cs_hash, u32 x, u32 y, u32 z) {
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    if (!entries.empty() && entries.back().compute && !entries.back().shaders.empty() &&
        entries.back().shaders[0] == cs_hash) {
        ++entries.back().draws;
    } else {
        entries.push_back({.compute = true, .draws = 1, .shaders = {cs_hash}});
        entries.back().note = std::format("groups {}x{}x{}", x, y, z);
    }
    AddSampled(entries.back());
    AddBuffers(entries.back());
    pass_open = false;
}

void FrameCapture::Buffer(u64 stage_hash, u32 slot, VAddr address, const void* data, u64 size) {
    const u64 bytes = std::min<u64>(size, 1024) & ~u64(3);
    const auto* words = static_cast<const float*>(data);
    pending_buffers.push_back({stage_hash, slot, address, size,
                               std::vector<float>(words, words + bytes / 4)});
}

void FrameCapture::Sampled(const VideoCore::ImageInfo& info, bool storage) {
    if (pending_sampled.size() < 64) {
        pending_sampled.emplace_back(ToTarget(info), storage);
    }
}

void FrameCapture::Note(const char* text) {
    if (!entries.empty()) {
        entries.back().note += text;
    }
}

} // namespace Vulkan
