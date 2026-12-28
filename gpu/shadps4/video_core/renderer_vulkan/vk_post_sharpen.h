// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

// RCAS reads adjacent pixels. Keep an immutable copy, with no sRGB decode or format conversion.
// The caller supplies a finished scene in General and receives it back in General before UI.
inline void RecordPostSharpen(vk::CommandBuffer cmd, vk::Pipeline pipeline, vk::PipelineLayout layout,
                              vk::Image target, vk::ImageView output, vk::Image copy,
                              vk::ImageView input, vk::Extent2D size, float strength,
                              const vk::detail::DispatchLoaderDynamic& d) {
    using Stage = vk::PipelineStageFlagBits2;
    using Access = vk::AccessFlagBits2;
    constexpr auto rw = Access::eMemoryRead | Access::eMemoryWrite;
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const std::array<vk::ImageMemoryBarrier2, 2> prepare{{
        {.srcStageMask = Stage::eAllCommands, .srcAccessMask = rw,
         .dstStageMask = Stage::eCopy, .dstAccessMask = Access::eTransferRead,
         .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eTransferSrcOptimal,
         .image = target, .subresourceRange = range},
        {.srcStageMask = Stage::eAllCommands, .srcAccessMask = rw,
         .dstStageMask = Stage::eCopy, .dstAccessMask = Access::eTransferWrite,
         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
         .image = copy, .subresourceRange = range},
    }};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = prepare.data()}, d);
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::ImageCopy region{.srcSubresource = layer, .dstSubresource = layer,
                               .extent = {size.width, size.height, 1}};
    cmd.copyImage(target, vk::ImageLayout::eTransferSrcOptimal, copy,
                  vk::ImageLayout::eTransferDstOptimal, region, d);
    const std::array<vk::ImageMemoryBarrier2, 2> ready{{
        {.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferRead,
         .dstStageMask = Stage::eComputeShader, .dstAccessMask = Access::eShaderStorageWrite,
         .oldLayout = vk::ImageLayout::eTransferSrcOptimal, .newLayout = vk::ImageLayout::eGeneral,
         .image = target, .subresourceRange = range},
        {.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
         .dstStageMask = Stage::eComputeShader, .dstAccessMask = Access::eShaderStorageRead,
         .oldLayout = vk::ImageLayout::eTransferDstOptimal, .newLayout = vk::ImageLayout::eGeneral,
         .image = copy, .subresourceRange = range},
    }};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = ready.data()}, d);
    const std::array<vk::DescriptorImageInfo, 2> images{{
        {.imageView = input, .imageLayout = vk::ImageLayout::eGeneral},
        {.imageView = output, .imageLayout = vk::ImageLayout::eGeneral},
    }};
    std::array<vk::WriteDescriptorSet, 2> writes{};
    for (unsigned i = 0; i < 2; ++i) {
        writes[i] = {.dstBinding = i, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage,
                     .pImageInfo = &images[i]};
    }
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline, d);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes, d);
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(strength), &strength, d);
    cmd.dispatch((size.width + 7) / 8, (size.height + 7) / 8, 1, d);
    const vk::ImageMemoryBarrier2 written{
        .srcStageMask = Stage::eComputeShader, .srcAccessMask = Access::eShaderStorageWrite,
        .dstStageMask = Stage::eAllCommands, .dstAccessMask = rw,
        .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
        .image = target, .subresourceRange = range};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &written}, d);
}

} // namespace Vulkan
