// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_rr_guides.h"

#include <cstdio>

#include <vk_mem_alloc.h>

#include "video_core/host_shaders/rt_rr_guides_comp.h"
#include "video_core/host_shaders/rt_rr_water_comp.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

struct Push {
    std::array<float, 12> inv_view;
    std::array<float, 4> proj;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
};
static_assert(sizeof(Push) <= 128);

/// rt_rr_guides.comp's: Push, the Sharp highlights amount on metal and the wet ground's gloss.
struct GuidesPush {
    Push camera;
    float sharp_metal;
    float wet_gloss;
};
static_assert(sizeof(GuidesPush) <= 128);

constexpr std::array<vk::Format, 4> Formats = {
    vk::Format::eR16G16B16A16Sfloat, // diffuse albedo
    vk::Format::eR16G16B16A16Sfloat, // specular albedo
    vk::Format::eR16G16B16A16Sfloat, // normals
    vk::Format::eR16Sfloat,          // roughness
};

constexpr vk::DescriptorSetLayoutBinding Binding(u32 binding, vk::DescriptorType type) {
    return {.binding = binding,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute};
}

} // namespace

RtRrGuides::RtRrGuides(const Instance& instance_, Scheduler& scheduler_,
                       VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_images{instance_, scheduler_, texture_cache_, runtime_} {
    const auto device = instance.GetDevice();
    using Type = vk::DescriptorType;
    const std::array bindings = {
        Binding(0, Type::eSampledImage), Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage), Binding(3, Type::eSampledImage),
        Binding(4, Type::eSampledImage), Binding(5, Type::eStorageImage),
        Binding(6, Type::eStorageImage), Binding(7, Type::eStorageImage),
        Binding(8, Type::eStorageImage),
    };
    layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(GuidesPush)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(RT_RR_GUIDES_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);

    // PatchWater: the water draws' raw surface in, three of the guides out.
    const std::array water_bindings = {
        Binding(0, Type::eStorageImage), Binding(1, Type::eStorageImage),
        Binding(2, Type::eStorageImage), Binding(3, Type::eStorageImage),
    };
    water_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(water_bindings.size()),
        .pBindings = water_bindings.data(),
    }));
    const vk::PushConstantRange water_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(Push)};
    water_pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*water_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &water_range,
    }));
    const auto water_module = CompileSPV(RT_RR_WATER_COMP, device);
    water_pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = water_module,
                          .pName = "main"},
                .layout = *water_pipeline_layout,
            }));
    device.destroyShaderModule(water_module);
}

RtRrGuides::~RtRrGuides() {
    Release();
}

void RtRrGuides::Release() {
    for (auto& image : images) {
        if (image.image) {
            // A frame in flight (or DLSS) may still read it.
            scheduler.DeferOperation([allocator = instance.GetAllocator(), raw = image.image,
                                      allocation = image.allocation,
                                      view = std::make_shared<vk::UniqueImageView>(
                                          std::move(image.view))] {
                view->reset();
                vmaDestroyImage(allocator, VkImage(raw), allocation);
            });
        }
        image = {};
    }
    width = height = 0;
    guides = {};
}

bool RtRrGuides::Reserve(u32 w, u32 h) {
    if (width == w && height == h) {
        return true;
    }
    Release();
    const auto device = instance.GetDevice();
    for (size_t i = 0; i < images.size(); ++i) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VkFormat(Formats[i]),
            .extent = {w, h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage raw{};
        if (vmaCreateImage(instance.GetAllocator(), &info, &alloc, &raw, &images[i].allocation,
                           nullptr) != VK_SUCCESS) {
            std::printf("RT RR guides: image creation failed (%ux%u)\n", w, h);
            Release();
            return false;
        }
        images[i].image = vk::Image{raw};
        images[i].view = Check(device.createImageViewUnique({
            .image = images[i].image,
            .viewType = vk::ImageViewType::e2D,
            .format = Formats[i],
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    }
    width = w;
    height = h;
    const auto resource = [&](size_t i) {
        return Dlss::Resource{images[i].image, *images[i].view, Formats[i],
                              vk::ImageAspectFlagBits::eColor, w, h};
    };
    guides = {resource(0), resource(1), resource(2), resource(3)};
    std::printf("RT RR guides: %ux%u (%.0f MiB)\n", w, h,
                double(w) * h * (8 * 3 + 2) / (1024.0 * 1024.0));
    return true;
}

bool RtRrGuides::Record(const Inputs& inputs, const CameraMotion::View& view, float sharp_metal,
                        float wet_gloss) {
    if (!inputs.depth || !inputs.normal || !inputs.gloss || !inputs.albedo || !inputs.specular ||
        !view.valid) {
        return false;
    }
    // The guides at the size the scene is drawn at (RtSceneImages: the live path's reduced
    // proxies below Native AA): Ray Reconstruction wants them at its render size.
    const auto depth_at = scene_images.Describe(inputs.depth);
    const std::array<VideoCore::ImageId, 4> gbuffer_ids = {inputs.normal, inputs.gloss,
                                                          inputs.albedo, inputs.specular};
    const u32 w = depth_at.width, h = depth_at.height;
    const auto depth_format = depth_at.image->info.pixel_format;
    bool fits = depth_format == vk::Format::eD32Sfloat ||
                depth_format == vk::Format::eD32SfloatS8Uint;
    for (const auto id : gbuffer_ids) {
        const auto at = scene_images.Describe(id);
        const auto format = at.image->info.pixel_format;
        fits = fits && at.width == w && at.height == h &&
               (format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb);
    }
    if (!fits) {
        if (!warned) {
            warned = true;
            std::printf("RT RR guides: skipped (depth %s %ux%u, G-buffer sizes differ)\n",
                        vk::to_string(depth_format).c_str(), w, h);
        }
        return false;
    }
    if (!Reserve(w, h)) {
        return false;
    }
    guides.specular_hit_distance = {}; // this frame's reflections are not traced yet

    const RtProfileScope profile{"RT RR guides"};
    scheduler.EndRendering();
    constexpr auto read = vk::AccessFlagBits2::eShaderRead;
    std::array<RtSceneImage, 5> bound{};
    bound[0] = scene_images.Bind(inputs.depth, depth_format, vk::ImageAspectFlagBits::eDepth,
                                 std::nullopt, read);
    // G-buffer 2 is the sRGB albedo (read linear); the others RGBA8 unorm.
    std::array<vk::ImageView, 4> views{};
    for (size_t i = 0; i < gbuffer_ids.size(); ++i) {
        bound[i + 1] = scene_images.Bind(
            gbuffer_ids[i], i == 2 ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm,
            vk::ImageAspectFlagBits::eColor, std::nullopt, read);
        views[i] = bound[i + 1].view;
    }
    const vk::ImageView depth_view = bound[0].view;
    runtime.FlushBarriers();
    const auto device = instance.GetDevice();

    const auto cmdbuf = scheduler.CommandBuffer();
    // Rewritten whole every frame: from undefined, after last frame's DLSS read them.
    std::array<vk::ImageMemoryBarrier2, 4> to_write{};
    for (size_t i = 0; i < images.size(); ++i) {
        to_write[i] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = images[i].image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
    }
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(to_write.size()),
                             .pImageMemoryBarriers = to_write.data()});

    const auto sampled = [](vk::ImageView v) {
        return vk::DescriptorImageInfo{.imageView = v, .imageLayout = vk::ImageLayout::eGeneral};
    };
    const std::array<vk::DescriptorImageInfo, 9> infos = {
        sampled(depth_view),         sampled(views[0]),           sampled(views[1]),
        sampled(views[2]),           sampled(views[3]),           sampled(*images[0].view),
        sampled(*images[1].view),    sampled(*images[2].view),    sampled(*images[3].view),
    };
    std::array<vk::WriteDescriptorSet, 9> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = i < 5 ? vk::DescriptorType::eSampledImage
                                             : vk::DescriptorType::eStorageImage,
                     .pImageInfo = &infos[i]};
    }
    const GuidesPush push{
        .camera = {.inv_view = view.inv_view,
                   .proj = view.proj,
                   .size = {float(w), float(h)},
                   .jitter = view.jitter},
        .sharp_metal = sharp_metal,
        .wet_gloss = wet_gloss,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);

    // DLSS reads them later in the frame (General layout).
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});

    for (const auto& image : bound) {
        scene_images.Release(image);
    }
    return true;
}

bool RtRrGuides::SetSpecularHitDistance(const Dlss::Resource& hit_distance,
                                        const CameraMotion& camera) {
    guides.specular_hit_distance = {};
    if (!hit_distance.image || hit_distance.width != width || hit_distance.height != height ||
        !camera.ViewTransforms(guides.world_to_view, guides.view_to_clip)) {
        return false;
    }
    guides.specular_hit_distance = hit_distance;
    return true;
}

void RtRrGuides::PatchWater(VideoCore::ImageId picture, const CameraMotion::View& view) {
    constexpr auto picture_format = vk::Format::eR16G16B16A16Sfloat;
    const auto picture_at = picture ? scene_images.Describe(picture) : RtSceneImages::Described{};
    const bool fits = picture_at.image && width != 0 && view.valid &&
                      picture_at.image->info.pixel_format == picture_format &&
                      picture_at.width == width && picture_at.height == height &&
                      bool(picture_at.image->usage_flags & vk::ImageUsageFlagBits::eStorage);
    if (fits != water_logged) {
        water_logged = fits;
        std::printf("RT RR guides: water pixels %s\n",
                    fits ? "rewritten as water (normal, roughness, Fresnel)"
                         : "left as the floor under them (the water's picture does not fit)");
    }
    if (!fits) {
        return;
    }
    const RtProfileScope profile{"RT RR guides: water"};
    scheduler.EndRendering();
    const RtSceneImage surface = scene_images.Bind(
        picture, picture_format, vk::ImageAspectFlagBits::eColor,
        vk::ImageUsageFlags{vk::ImageUsageFlagBits::eStorage}, vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    // The guides are in General since Record; its barrier covered reads only.
    const vk::MemoryBarrier2 to_write{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_write});

    const auto general = [](vk::ImageView v) {
        return vk::DescriptorImageInfo{.imageView = v, .imageLayout = vk::ImageLayout::eGeneral};
    };
    const std::array<vk::DescriptorImageInfo, 4> infos = {
        general(surface.view),     // the water draws' raw surface
        general(*images[1].view),  // specular albedo
        general(*images[2].view),  // normals
        general(*images[3].view),  // roughness
    };
    std::array<vk::WriteDescriptorSet, 4> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage,
                     .pImageInfo = &infos[i]};
    }
    const Push push{.inv_view = view.inv_view,
                    .proj = view.proj,
                    .size = {float(width), float(height)},
                    .jitter = view.jitter};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *water_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *water_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*water_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);

    // DLSS reads them later in the frame.
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    scene_images.Release(surface);
}

} // namespace Vulkan
