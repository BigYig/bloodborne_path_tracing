// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_alpha_textures.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include <vk_mem_alloc.h>
#include <xxhash.h>

#include "video_core/host_shaders/rt_alpha_copy_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

struct CopyPush {
    u32 layer;
    u32 size;
    float lod;
};

vk::UniqueSampler LinearRepeat(vk::Device device) {
    return Check(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eRepeat,
        .addressModeV = vk::SamplerAddressMode::eRepeat,
        .addressModeW = vk::SamplerAddressMode::eRepeat,
        .maxLod = VK_LOD_CLAMP_NONE,
    }));
}

} // namespace

RtAlphaTextures::RtAlphaTextures(const Instance& instance_, Scheduler& scheduler_,
                                 VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_} {
    const auto device = instance.GetDevice();
    const VkImageCreateInfo image_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UNORM,
        .extent = {Size, Size, 1},
        .mipLevels = 1,
        .arrayLayers = Layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
    };
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &raw, &allocation,
                       nullptr) != VK_SUCCESS) {
        std::printf("RT alpha: texture array creation failed, alpha-tested casters are off\n");
        return;
    }
    image = vk::Image{raw};
    RtBuffer::device_bytes += u64(Layers) * Size * Size; // the RT memory report
    const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eColor, 0, 1, 0, Layers};
    storage_view = Check(device.createImageViewUnique({
        .image = image,
        .viewType = vk::ImageViewType::e2DArray,
        .format = vk::Format::eR8Unorm,
        .subresourceRange = all,
    }));
    sampler = LinearRepeat(device);
    source_sampler = LinearRepeat(device);

    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings = {{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                      .offset = 0,
                                      .size = sizeof(CopyPush)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(RT_ALPHA_COPY_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
    // Last: Enabled() tests it.
    view = Check(device.createImageViewUnique({
        .image = image,
        .viewType = vk::ImageViewType::e2DArray,
        .format = vk::Format::eR8Unorm,
        .subresourceRange = all,
    }));
    std::printf("RT alpha: on (%u layers of %ux%u, %u MiB)\n", Layers, Size, Size,
                Layers * Size * Size >> 20);
}

RtAlphaTextures::~RtAlphaTextures() {
    if (image) {
        scheduler.Finish();
        view.reset();
        storage_view.reset();
        vmaDestroyImage(instance.GetAllocator(), VkImage(image), allocation);
        RtBuffer::device_bytes -= u64(Layers) * Size * Size;
    }
}

std::optional<u32> RtAlphaTextures::Request(const AmdGpu::Image& sharp,
                                            const Shader::ImageResource& resource) {
    if (!Enabled() || !sharp.base_address) {
        return std::nullopt;
    }
    const u64 key = XXH3_64bits(&sharp, sizeof(sharp));
    if (const auto it = layers.find(key); it != layers.end()) {
        return it->second;
    }
    if (layers.size() >= Layers) {
        if (!full_logged) {
            full_logged = true;
            std::printf("RT alpha: all %u texture layers in use, later alpha-tested casters "
                        "are not traced\n",
                        Layers);
        }
        return std::nullopt;
    }
    const u32 layer = u32(layers.size());
    layers.emplace(key, layer);
    pending.push_back({sharp, resource, layer});
    return layer;
}

void RtAlphaTextures::Flush(u64 cache_generation) {
    if (!Enabled()) {
        return;
    }
    if (cache_generation != generation) {
        generation = cache_generation;
        layers.clear();
#ifndef BB_PT_PUBLIC
        copied_layers.reset();
#endif
        pending.clear();
        full_logged = false;
    }
    if (pending.empty()) {
        return;
    }
    const RtProfileScope profile{"RT alpha texture copies"};
    scheduler.EndRendering();
    if (!initialized) {
        initialized = true;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, Layers},
        };
        scheduler.CommandBuffer().pipelineBarrier2(
            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    }
    for (const auto& request : pending) {
        Copy(request);
    }
    pending.clear();
    // Copies -> shadow rays (and later copies into other layers).
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    scheduler.CommandBuffer().pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    if ((copied + failed) % 64 < 1 || copied + failed < 8) {
        std::printf("RT alpha: %u textures copied, %u failed, %zu layers in use\n", copied, failed,
                    layers.size());
    }
}

// One texture: its own view of the sampled levels (2D, the shader's component mapping), the
// level whose size is nearest the layer's sampled, alpha into the layer.
void RtAlphaTextures::Copy(const Pending& request) {
    VideoCore::TextureCache::ImageDesc desc{request.sharp, request.resource};
    if (desc.type != VideoCore::TextureCache::BindingType::Texture ||
        desc.view_info.type != AmdGpu::ImageType::Color2D) {
        ++failed;
        return;
    }
    const auto image_id = texture_cache.FindImage(desc);
    if (!image_id) {
        ++failed;
        return;
    }
    texture_cache.UpdateImage(image_id);
    auto& source = texture_cache.GetImage(image_id);
    if (!source.backing) {
        ++failed;
        return;
    }
    const auto& range = desc.view_info.range;
    const u32 levels = std::max(range.extent.levels, 1u);
    const auto device = instance.GetDevice();
    // Sampled only: the image's other usages (storage) need not suit this format (BC).
    const vk::ImageViewUsageCreateInfo usage{.usage = vk::ImageUsageFlagBits::eSampled};
    const auto source_view = Check(device.createImageView({
        .pNext = &usage,
        .image = vk::Image(source.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = desc.view_info.format,
        .components = desc.view_info.mapping,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, range.base.level, levels,
                             range.base.layer, 1},
    }));
    runtime.Transit(&source, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    const u32 width = std::max(source.info.size.width >> range.base.level, 1u);
    const u32 height = std::max(source.info.size.height >> range.base.level, 1u);
    const CopyPush push{
        .layer = request.layer,
        .size = Size,
        .lod = std::clamp(std::log2(float(std::max(width, height)) / float(Size)), 0.0f,
                          float(levels - 1)),
    };
    const vk::DescriptorImageInfo source_info{
        .sampler = *source_sampler,
        .imageView = source_view,
        .imageLayout = vk::ImageLayout::eGeneral,
    };
    const vk::DescriptorImageInfo target_info{.imageView = *storage_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .pImageInfo = &source_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &target_info},
    }};
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    cmdbuf.dispatch((Size + 7) / 8, (Size + 7) / 8, 1);
    scheduler.DeferOperation([device, source_view] { device.destroyImageView(source_view); });
#ifndef BB_PT_PUBLIC
    copied_layers.set(request.layer);
#endif
    ++copied;
}

} // namespace Vulkan
