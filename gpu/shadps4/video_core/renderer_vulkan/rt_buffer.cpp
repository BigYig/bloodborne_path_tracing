// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_buffer.h"

#include <cstdio>
#include <map>
#include <mutex>

#include "video_core/renderer_vulkan/vk_instance.h"

#include <vk_mem_alloc.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Vulkan {

namespace {
// Live buffers by device address: size, host-visible, the creating code (offset into the
// executable).
struct Registered {
    u64 size;
    bool host;
    u64 caller;
};
std::mutex registry_mutex;
std::map<u64, Registered> registry;

u64 ExecutableOffset(void* code) {
#ifdef _WIN32
    return u64(reinterpret_cast<uintptr_t>(code) -
               reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)));
#else
    return u64(reinterpret_cast<uintptr_t>(code));
#endif
}

void Print(const char* what, u64 address, const Registered& r, u64 fault) {
    std::printf("  %s: %s buffer 0x%llx-0x%llx (%.2f MiB), fault at +0x%llx, created by "
                "exe+0x%llx\n",
                what, r.host ? "host" : "device", (unsigned long long)address,
                (unsigned long long)(address + r.size), double(r.size) / (1024.0 * 1024.0),
                (unsigned long long)(fault - address), (unsigned long long)r.caller);
}
} // namespace

void RtBuffer::DescribeAddress(u64 address) {
    std::scoped_lock lock{registry_mutex};
    auto above = registry.upper_bound(address);
    if (above != registry.begin()) {
        const auto below = std::prev(above);
        if (address < below->first + below->second.size) {
            Print("inside", below->first, below->second, address);
            return;
        }
        Print("nearest below", below->first, below->second, address);
    }
    if (above != registry.end()) {
        Print("nearest above", above->first, above->second, address);
    }
    std::printf("  (not inside any of the %zu live RT buffers)\n", registry.size());
}

RtBuffer::~RtBuffer() {
    if (address) {
        std::scoped_lock lock{registry_mutex};
        registry.erase(address);
    }
    if (buffer) {
        (host ? host_bytes : device_bytes) -= size;
        vmaDestroyBuffer(allocator, buffer, allocation);
    }
}

std::unique_ptr<RtBuffer> RtBuffer::Create(const Instance& instance, vk::DeviceSize size,
                                           vk::BufferUsageFlags usage, Memory memory) {
    const bool host = memory != Memory::Device;
    usage |= vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = static_cast<VkBufferUsageFlags>(usage),
    };
    VmaAllocationCreateInfo alloc_ci{.usage = VMA_MEMORY_USAGE_AUTO};
    if (host) {
        alloc_ci.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         (memory == Memory::Readback
                              ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                              : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    } else {
        alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    auto result = std::make_unique<RtBuffer>();
    result->allocator = instance.GetAllocator();
    VkBuffer raw{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(result->allocator, &buffer_ci, &alloc_ci, &raw, &result->allocation,
                        &info) != VK_SUCCESS) {
        return nullptr;
    }
    result->buffer = raw;
    result->size = size;
    result->host = host;
    (host ? host_bytes : device_bytes) += size;
    result->mapped = info.pMappedData;
    result->address = instance.GetDevice().getBufferAddress({.buffer = result->buffer});
    if (!result->address || (host && !result->mapped)) {
        result->address = 0;
        return nullptr;
    }
    {
        std::scoped_lock lock{registry_mutex};
        registry[result->address] = {u64(size), host,
                                     ExecutableOffset(__builtin_return_address(0))};
    }
    return result;
}

} // namespace Vulkan
