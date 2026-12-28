// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <memory>

#include "video_core/renderer_vulkan/vk_common.h"

struct VmaAllocator_T;

namespace nrd {
struct CommonSettings;
enum class ResourceType : std::uint32_t;
} // namespace nrd

namespace Vulkan {

enum class NrdSignal { Diffuse, Specular };

class RtNrd {
public:
    RtNrd(vk::PhysicalDevice physical_device, vk::Device device, VmaAllocator_T* allocator,
          bool half = false, NrdSignal signal = NrdSignal::Diffuse);
    ~RtNrd();

    // Record on one ordered compute-capable queue. Keep this object alive until the last
    // command buffer that references it has completed. Create a new object for a new extent.
    bool Prepare(vk::CommandBuffer cmd, std::uint32_t width, std::uint32_t height);
    bool Run(vk::CommandBuffer cmd, const nrd::CommonSettings& settings,
             bool narrow_prepass = false);
    vk::ImageView View(nrd::ResourceType type) const;
    const char* Error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
