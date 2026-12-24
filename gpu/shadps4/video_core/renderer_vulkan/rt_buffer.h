// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: RT-owned buffers (docs/RT_SHADOWS.md). Never buffer-cache buffers: those lack the
// acceleration structure usages and can be recreated in the middle of a frame.
#pragma once

#include <atomic>
#include <memory>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaAllocation)

namespace Vulkan {

class Instance;

struct RtBuffer {
    VmaAllocator allocator{};
    vk::Buffer buffer{};
    VmaAllocation allocation{};
    u64 address = 0;       ///< buffer device address
    void* mapped = nullptr; ///< host-visible buffers only
    vk::DeviceSize size = 0;
    bool host = false;

    ~RtBuffer();

    /// Bytes held by all RtBuffers (docs/RT_SHADOWS.md, "RT memory"): device, host-visible.
    static inline std::atomic<u64> device_bytes{0}, host_bytes{0};

    enum class Memory {
        Device,   ///< device local, not mapped
        Upload,   ///< host-visible, coherent, mapped; the CPU only writes (sequentially)
        Readback, ///< host-visible, coherent, mapped, cached: the CPU also reads it. Reading
                  ///< Upload memory (often uncached VRAM) is very slow.
    };

    /// Storage + device address usage is always added. Null on failure.
    static std::unique_ptr<RtBuffer> Create(const Instance& instance, vk::DeviceSize size,
                                            vk::BufferUsageFlags usage, Memory memory);

    /// Prints the live RtBuffer holding the device address `address` (with the code that
    /// created it, as an offset into the executable for addr2line), else the nearest ones
    /// below and above it (RtBreadcrumbs::ReportDeviceFault).
    static void DescribeAddress(u64 address);
};

} // namespace Vulkan
