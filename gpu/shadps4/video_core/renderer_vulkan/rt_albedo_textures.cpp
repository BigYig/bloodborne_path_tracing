// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_albedo_textures.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include <vk_mem_alloc.h>
#include <xxhash.h>

#include "video_core/host_shaders/rt_albedo_copy_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/texture_cache.h"
#include "core/memory.h"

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

RtAlbedoTextures::RtAlbedoTextures(const Instance& instance_, Scheduler& scheduler_,
                                   VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                                   Core::MemoryManager& memory_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, memory{memory_} {
    const auto device = instance.GetDevice();
    // UNORM storage views write it, an sRGB view samples it (compatible formats).
    const std::array<VkFormat, 2> formats = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    const VkImageFormatListCreateInfo format_list{
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = u32(formats.size()),
        .pViewFormats = formats.data(),
    };
    const VkImageCreateInfo image_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &format_list,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {Size, Size, 1},
        .mipLevels = Levels,
        .arrayLayers = Layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
    };
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &raw, &allocation,
                       nullptr) != VK_SUCCESS) {
        std::printf("RT albedo: texture array creation failed, textures at hits are off\n");
        return;
    }
    image = vk::Image{raw};
    for (u32 level = 0; level < Levels; ++level) {
        bytes += u64(Layers) * (Size >> level) * (Size >> level) * 4;
    }
    RtBuffer::device_bytes += bytes; // the RT memory report
    const vk::ImageViewUsageCreateInfo storage_usage{.usage = vk::ImageUsageFlagBits::eStorage};
    for (u32 level = 0; level < Levels; ++level) {
        storage_views.push_back(Check(device.createImageViewUnique({
            .pNext = &storage_usage,
            .image = image,
            .viewType = vk::ImageViewType::e2DArray,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, 1, 0, Layers},
        })));
    }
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
    const auto module = CompileSPV(RT_ALBEDO_COPY_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
    // Last: Enabled() tests it.
    const vk::ImageViewUsageCreateInfo sampled_usage{.usage = vk::ImageUsageFlagBits::eSampled};
    view = Check(device.createImageViewUnique({
        .pNext = &sampled_usage,
        .image = image,
        .viewType = vk::ImageViewType::e2DArray,
        .format = vk::Format::eR8G8B8A8Srgb,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, Levels, 0, Layers},
    }));
    std::printf("RT albedo: on (%u layers of %ux%u, %u levels, %.0f MiB)\n", Layers, Size, Size,
                Levels, double(bytes) / (1 << 20));
}

RtAlbedoTextures::~RtAlbedoTextures() {
    if (image) {
        scheduler.Finish();
        view.reset();
        storage_views.clear();
        vmaDestroyImage(instance.GetAllocator(), VkImage(image), allocation);
        RtBuffer::device_bytes -= bytes;
    }
}

std::optional<u32> RtAlbedoTextures::Request(const AmdGpu::Image& sharp,
                                             const Shader::ImageResource& resource) {
    if (!Enabled() || !sharp.base_address) {
        return std::nullopt;
    }
    const u64 key = XXH3_64bits(&sharp, sizeof(sharp));
    if (const auto it = layers.find(key); it != layers.end()) {
        return it->second != NoLayer ? std::optional<u32>{it->second} : std::nullopt;
    }
    const u64 content = ContentKey(sharp, resource);
    if (const auto it = contents.find(content); it != contents.end()) {
        layers.emplace(key, it->second);
        ++shared;
        return it->second;
    }
    if (contents.size() >= Layers) {
        if (!full_logged) {
            full_logged = true;
            std::printf("RT albedo: all %u texture layers in use, later surfaces keep the "
                        "constant albedo\n",
                        Layers);
        }
        layers.emplace(key, NoLayer); // not hashed again for every draw
        return std::nullopt;
    }
    const u32 layer = u32(contents.size());
    layers.emplace(key, layer);
    contents.emplace(content, layer);
    pending.push_back({sharp, resource, layer});
    return layer;
}

u64 RtAlbedoTextures::ContentKey(const AmdGpu::Image& sharp,
                                 const Shader::ImageResource& resource) const {
    AmdGpu::Image description = sharp;
    description.base_address = 0;
    // Guest memory is at the same host address (core/memory.h).
    const VAddr address = sharp.base_address << 8;
    const u64 size = std::min<u64>(VideoCore::ImageInfo(sharp, resource).guest_size, ContentBytes);
    const u64 readable = memory.IsValidGpuMapping(address, 0) ? memory.ClampRangeSize(address, size)
                                                              : 0;
    if (!readable) {
        return XXH3_64bits(&sharp, sizeof(sharp)) ^ 1; // unreadable: by address alone
    }
    u64 hash = XXH3_64bits(&description, sizeof(description)) ^ readable;
    const auto* data = reinterpret_cast<const u8*>(address);
    // Larger data: pieces spread evenly over it (a megabyte for every new texture is
    // milliseconds a frame while an area streams in).
    constexpr u64 Piece = 4096, Pieces = 16;
    if (readable <= Piece * Pieces) {
        return XXH3_64bits_withSeed(data, readable, hash);
    }
    const u64 step = (readable - Piece) / (Pieces - 1);
    for (u64 i = 0; i < Pieces; ++i) {
        hash = XXH3_64bits_withSeed(data + i * step, Piece, hash);
    }
    return hash;
}

void RtAlbedoTextures::Flush(u64 cache_generation) {
    if (!Enabled()) {
        return;
    }
    if (cache_generation != generation) {
        generation = cache_generation;
        layers.clear();
        contents.clear();
        pending.clear();
        full_logged = false;
    }
    if (pending.empty() && initialized) {
        return;
    }
    const RtProfileScope profile{"RT albedo texture copies"};
    scheduler.EndRendering();
    if (!initialized) {
        // Into the general layout once (also before any copy: the RT passes may sample it).
        initialized = true;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, Levels, 0, Layers},
        };
        scheduler.CommandBuffer().pipelineBarrier2(
            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    }
    for (const auto& request : pending) {
        Copy(request);
    }
    const bool logged = !pending.empty() && ((copied + failed) % 64 < pending.size() ||
                                             copied + failed < 8);
    pending.clear();
    // Copies -> RT passes (and later copies into other layers).
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    scheduler.CommandBuffer().pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    if (logged) {
        std::printf("RT albedo: %u textures copied, %u failed, %zu layers in use; %llu textures "
                    "at other addresses with the same contents share a layer\n",
                    copied, failed, contents.size(), (unsigned long long)shared);
    }
}

// One texture: its own view of the sampled levels (2D, the shader's component mapping and
// format), each array level resampled from the source level nearest its size.
void RtAlbedoTextures::Copy(const Pending& request) {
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
    const vk::DescriptorImageInfo source_info{
        .sampler = *source_sampler,
        .imageView = source_view,
        .imageLayout = vk::ImageLayout::eGeneral,
    };
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    for (u32 level = 0; level < Levels; ++level) {
        const u32 size = Size >> level;
        const CopyPush push{
            .layer = request.layer,
            .size = size,
            .lod = std::clamp(std::log2(float(std::max(width, height)) / float(size)), 0.0f,
                              float(levels - 1)),
        };
        const vk::DescriptorImageInfo target_info{.imageView = *storage_views[level],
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
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
        cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                             &push);
        cmdbuf.dispatch((size + 7) / 8, (size + 7) / 8, 1);
    }
    scheduler.DeferOperation([device, source_view] { device.destroyImageView(source_view); });
    ++copied;
}

} // namespace Vulkan
