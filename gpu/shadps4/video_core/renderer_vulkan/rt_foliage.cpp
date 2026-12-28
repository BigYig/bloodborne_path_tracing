// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_foliage.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <vk_mem_alloc.h>

#include "video_core/host_shaders/rt_foliage_comp.h"
#include "video_core/host_shaders/rt_foliage_highlight_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"
#include "bbport_mesh_highlight.h"
#include "bbport_settings.h"

namespace Vulkan {

struct RtFoliage::PushConstants {
    std::array<float, 12> inv_view;
    std::array<float, 4> proj;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    u32 probe; ///< x | y << 16 (~0: none)
    u32 pick;  ///< 1: the probe picks the nearest mesh on the ray, cut-outs solid
    u32 highlight = ~0u;      ///< HIGHLIGHT: the picked mesh
    u32 stage = 0;            ///< Highlight: 0 mesh pixels, 1 outline. Voting: 0 automatic, 1 manual.
    std::array<s32, 4> box{}; ///< HIGHLIGHT: the pixels to test, first and last
};

namespace {

constexpr u32 ProbeAt = 3;
/// Cache entries with a foliage vote (rt_foliage.comp SurfaceEntries).
constexpr u32 VoteEntries = 16384;
/// Sampled pixels (one in 64, over ~30 frames) an entry must be met at in front of the game's
/// surface to be taken out of the scene: a handful of stray rays is not a mesh.
constexpr u32 PhantomMinVotes = 8;

/// Pixels added round the picked mesh's box: the mask's line and rounding.
constexpr s32 MaskMargin = 4;

constexpr vk::DescriptorSetLayoutBinding Binding(u32 binding, vk::DescriptorType type) {
    return {.binding = binding,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute};
}

/// The corners of `e`'s box on screen (shares of a `width` x `height` frame, this frame's
/// jitter in) as `view` sees it; false when one is behind the camera. inv_view is a rotation
/// and a translation, so world -> view is its transpose; the projection is rt_foliage.comp
/// ViewFromDepth backwards.
bool BoxOnScreen(const Rt::Entry& e, const CameraMotion::View& view, u32 width, u32 height,
                 float u[8], float v[8]) {
    if (!view.valid || width == 0 || height == 0) {
        return false;
    }
    const auto& iv = view.inv_view;
    for (int c = 0; c < 8; ++c) {
        const float w[3] = {(c & 1) ? e.max[0] : e.min[0], (c & 2) ? e.max[1] : e.min[1],
                            (c & 4) ? e.max[2] : e.min[2]};
        float d[3], p[3];
        for (int k = 0; k < 3; ++k) {
            d[k] = w[k] - iv[k * 4 + 3];
        }
        for (int k = 0; k < 3; ++k) {
            p[k] = iv[k] * d[0] + iv[4 + k] * d[1] + iv[8 + k] * d[2];
        }
        if (p[2] >= -1e-3f) {
            return false;
        }
        const float ndc_x = p[0] * view.proj[0] / p[2];
        const float ndc_y = p[1] * view.proj[1] / p[2];
        u[c] = (ndc_x + 1.0f) * 0.5f + view.jitter[0] / float(width);
        v[c] = (1.0f - ndc_y) * 0.5f + view.jitter[1] / float(height);
    }
    return true;
}

} // namespace

RtFoliage::RtFoliage(const Instance& instance_, Scheduler& scheduler_,
                     VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                     RtGeometryCache& cache_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_images{instance_, scheduler_, texture_cache_, runtime_},
      cache{cache_} {
    static_assert(sizeof(PushConstants) <= 128);
    const auto device = instance.GetDevice();
    const std::array bindings = {
        Binding(0, vk::DescriptorType::eSampledImage),
        Binding(1, vk::DescriptorType::eSampledImage),
        Binding(2, vk::DescriptorType::eAccelerationStructureKHR),
        Binding(3, vk::DescriptorType::eStorageBuffer),
        Binding(4, vk::DescriptorType::eCombinedImageSampler),
        Binding(5, vk::DescriptorType::eStorageBuffer),
        Binding(6, vk::DescriptorType::eStorageBuffer),
        Binding(7, vk::DescriptorType::eStorageBuffer),
    };
    layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                      .offset = 0,
                                      .size = sizeof(PushConstants)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(RT_FOLIAGE_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
    // The picked mesh's mask (rt_foliage.comp HIGHLIGHT).
    const std::array highlight_bindings = {
        Binding(0, vk::DescriptorType::eSampledImage),
        Binding(2, vk::DescriptorType::eAccelerationStructureKHR),
        Binding(3, vk::DescriptorType::eStorageBuffer),
        Binding(4, vk::DescriptorType::eCombinedImageSampler),
        Binding(8, vk::DescriptorType::eStorageImage),
    };
    highlight_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(highlight_bindings.size()),
        .pBindings = highlight_bindings.data(),
    }));
    highlight_pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*highlight_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto highlight_module = CompileSPV(RT_FOLIAGE_HIGHLIGHT_COMP, device);
    highlight_pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = highlight_module,
                          .pName = "main"},
                .layout = *highlight_pipeline_layout,
            }));
    device.destroyShaderModule(highlight_module);
    stats = RtBuffer::Create(instance, StatsWords * 4, vk::BufferUsageFlagBits::eTransferDst,
                             RtBuffer::Memory::Readback);
    votes = RtBuffer::Create(instance, VoteEntries * 8, vk::BufferUsageFlagBits::eTransferDst,
                             RtBuffer::Memory::Device);
    phantoms = RtBuffer::Create(instance, VoteEntries * 4, vk::BufferUsageFlagBits::eTransferDst,
                                RtBuffer::Memory::Readback);
}

u64 RtFoliage::FoliageVotesAddress() const noexcept {
    return votes && votes_generation != ~0ull ? votes->address : 0;
}

RtFoliage::~RtFoliage() {
    // Drain GPU writes before freeing the mapped statistics and phantom votes.
    if (stats || phantoms) {
        std::scoped_lock lock{Scheduler::submit_mutex};
        const auto result = instance.GetDevice().waitIdle();
        if (result != vk::Result::eSuccess) {
            std::printf("RT foliage: device wait failed at shutdown (%s)\n",
                        vk::to_string(result).c_str());
        }
    }
    if (mask.image) {
        BbMeshHighlight::Get().view = 0;
        mask.view.reset();
        mask.tint.reset();
        vmaDestroyImage(instance.GetAllocator(), VkImage(mask.image), mask.allocation);
    }
}

std::array<s32, 2> RtFoliage::ProbePixel(float u, float v, u32 width, u32 height) {
    if (u < 0.0f || v < 0.0f || width == 0 || height == 0) {
        return {-1, -1};
    }
    return {std::min(s32(u * float(width)), s32(width) - 1),
            std::min(s32(v * float(height)), s32(height) - 1)};
}

bool RtFoliage::Record(const Images& images, const CameraMotion::View& view,
                       const Options& options) {
    if (!images.depth || !images.albedo || !view.valid || !stats || !votes || !phantoms ||
        !options.tlas || !options.alpha_table || !options.alpha_view || !options.alpha_sampler) {
        return false;
    }
    // The depth and albedo at the size the scene is drawn at (RtSceneImages).
    const auto depth_at = scene_images.Describe(images.depth);
    const auto albedo_at = scene_images.Describe(images.albedo);
    const u32 width = depth_at.width, height = depth_at.height;
    const auto depth_format = depth_at.image->info.pixel_format;
    if ((depth_format != vk::Format::eD32Sfloat && depth_format != vk::Format::eD32SfloatS8Uint) ||
        albedo_at.width != width || albedo_at.height != height) {
        if (!warned) {
            warned = true;
            std::printf("RT foliage: skipped (depth %s %ux%u, albedo %ux%u)\n",
                        vk::to_string(depth_format).c_str(), width, height, albedo_at.width,
                        albedo_at.height);
        }
        return false;
    }
    if (stats_tick && scheduler.IsFree(stats_tick)) {
        stats_tick = 0;
        std::array<u32, StatsWords> s{};
        std::memcpy(s.data(), stats->mapped, sizeof(s));
        PublishProbe(s);
        ReadPhantoms();
        if (records >= next_report) {
            Report(s);
        }
    }

    const RtProfileScope profile{"RT foliage votes"};
    scheduler.EndRendering();
    const auto read = vk::AccessFlagBits2::eShaderRead;
    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const RtSceneImage depth_bound = scene_images.Bind(
        images.depth, depth_format, vk::ImageAspectFlagBits::eDepth, std::nullopt, read);
    const RtSceneImage albedo_bound = scene_images.Bind(
        images.albedo, vk::Format::eR8G8B8A8Srgb, vk::ImageAspectFlagBits::eColor,
        vk::ImageUsageFlags{vk::ImageUsageFlagBits::eSampled}, read);
    const vk::ImageView depth_view = depth_bound.view, albedo_view = albedo_bound.view;
    runtime.FlushBarriers();
    const auto device = instance.GetDevice();

    const auto cmdbuf = scheduler.CommandBuffer();
    {
        // Last frame's pass may still use the votes and the stats (write after read).
        const vk::MemoryBarrier2 before{.srcStageMask = compute,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    }
    if (clear_stats) {
        clear_stats = false;
        cmdbuf.fillBuffer(stats->buffer, 0, VK_WHOLE_SIZE, 0);
    }
    if (clear_phantoms) {
        clear_phantoms = false;
        phantoms_since = cache.Frame();
        cmdbuf.fillBuffer(phantoms->buffer, 0, VK_WHOLE_SIZE, 0);
    }
    if (votes_generation != options.generation) {
        // A new area's cache entries: their votes start over.
        votes_generation = options.generation;
        cmdbuf.fillBuffer(votes->buffer, 0, VK_WHOLE_SIZE, 0);
    }
    const vk::MemoryBarrier2 cleared{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = compute,
        .dstAccessMask = read | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &cleared});

    // Picking sprites only: the mesh pick stays at its last pixel.
    const auto probe = options.pick_target == 2
                           ? reported_probe
                           : ProbePixel(options.probe_u, options.probe_v, width, height);
    const PushConstants push{
        .inv_view = view.inv_view,
        .proj = view.proj,
        .size = {float(width), float(height)},
        .jitter = view.jitter,
        .probe = probe[0] >= 0 && probe[1] >= 0 ? u32(probe[0]) | (u32(probe[1]) << 16) : ~0u,
        .pick = options.pick_target == 1 ? 1u : 0u,
#ifndef BB_PT_PUBLIC
        .stage = BbSettings::Get().rt_debug_manual_static_foliage.load() ? 1u : 0u,
#endif
    };
    reported_probe = probe;
    last_view = view;
    last_width = width;
    last_height = height;
    const std::array<vk::DescriptorImageInfo, 3> image_infos = {{
        {.imageView = depth_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.imageView = albedo_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.sampler = options.alpha_sampler,
         .imageView = options.alpha_view,
         .imageLayout = vk::ImageLayout::eGeneral},
    }};
    const std::array<vk::DescriptorBufferInfo, 4> buffer_infos = {{
        {options.alpha_table, 0, VK_WHOLE_SIZE},
        {stats->buffer, 0, VK_WHOLE_SIZE},
        {votes->buffer, 0, VK_WHOLE_SIZE},
        {phantoms->buffer, 0, VK_WHOLE_SIZE},
    }};
    const vk::WriteDescriptorSetAccelerationStructureKHR tlas_info{
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &options.tlas,
    };
    const auto image_write = [&](u32 binding, vk::DescriptorType type, u32 info) {
        return vk::WriteDescriptorSet{.dstBinding = binding,
                                      .descriptorCount = 1,
                                      .descriptorType = type,
                                      .pImageInfo = &image_infos[info]};
    };
    const auto buffer_write = [&](u32 binding, u32 info) {
        return vk::WriteDescriptorSet{.dstBinding = binding,
                                      .descriptorCount = 1,
                                      .descriptorType = vk::DescriptorType::eStorageBuffer,
                                      .pBufferInfo = &buffer_infos[info]};
    };
    const std::array writes = {
        image_write(0, vk::DescriptorType::eSampledImage, 0),
        image_write(1, vk::DescriptorType::eSampledImage, 1),
        vk::WriteDescriptorSet{.pNext = &tlas_info,
                               .dstBinding = 2,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        buffer_write(3, 0),
        image_write(4, vk::DescriptorType::eCombinedImageSampler, 2),
        buffer_write(5, 1),
        buffer_write(6, 2),
        buffer_write(7, 3),
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
    if (options.highlight >= 0) {
        RecordHighlight(cmdbuf, push, depth_view, view, options);
    }

    if (++records >= next_publish && !stats_tick) {
        next_publish = records + 30;
        stats_tick = scheduler.CurrentTick();
    }
    scene_images.Release(depth_bound);
    scene_images.Release(albedo_bound);
    return true;
}

bool RtFoliage::ReserveMask() {
    if (mask.image || mask.failed) {
        return !mask.failed;
    }
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UNORM,
        .extent = {MaskWidth, MaskHeight, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    if (vmaCreateImage(instance.GetAllocator(), &info, &alloc, &raw, &mask.allocation, nullptr) !=
        VK_SUCCESS) {
        mask.failed = true;
        std::printf("RT foliage: no image for the picked mesh's mask\n");
        return false;
    }
    mask.image = vk::Image{raw};
    const auto device = instance.GetDevice();
    const auto view_of = [&](const vk::ComponentMapping& components) {
        return Check(device.createImageViewUnique({
            .image = mask.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8Unorm,
            .components = components,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };
    mask.view = view_of({});
    mask.tint = view_of({vk::ComponentSwizzle::eOne, vk::ComponentSwizzle::eOne,
                         vk::ComponentSwizzle::eOne, vk::ComponentSwizzle::eR});
    return true;
}

void RtFoliage::RecordHighlight(vk::CommandBuffer cmdbuf, const PushConstants& vote_push,
                                vk::ImageView depth_view, const CameraMotion::View& view,
                                const Options& options) {
    const auto entries = cache.Entries();
    const u32 width = last_width, height = last_height;
    if (u32(options.highlight) >= entries.size() || width > MaskWidth || height > MaskHeight ||
        !ReserveMask()) {
        return;
    }
    const RtProfileScope profile{"RT picked mesh mask"};
    PushConstants push = vote_push;
    push.highlight = u32(options.highlight);
    // Only the pixels the mesh's box covers are tested (all of them when it reaches behind
    // the camera).
    push.box = {0, 0, s32(width) - 1, s32(height) - 1};
    float u[8], v[8];
    if (BoxOnScreen(entries[push.highlight], view, width, height, u, v)) {
        const auto [u_min, u_max] = std::minmax_element(u, u + 8);
        const auto [v_min, v_max] = std::minmax_element(v, v + 8);
        const auto pixel = [](float share, u32 size, s32 margin) {
            const float at = std::clamp(share, -1.0f, 2.0f) * float(size);
            return std::clamp(s32(at) + margin, 0, s32(size) - 1);
        };
        push.box = {pixel(*u_min, width, -MaskMargin), pixel(*v_min, height, -MaskMargin),
                    pixel(*u_max, width, MaskMargin), pixel(*v_max, height, MaskMargin)};
    }

    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const auto fragment = vk::PipelineStageFlagBits2::eFragmentShader;
    const auto shader_read = vk::AccessFlagBits2::eShaderRead;
    const auto shader_write = vk::AccessFlagBits2::eShaderWrite;
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const auto barrier = [&](vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                             vk::ImageLayout from = vk::ImageLayout::eGeneral) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = from,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = mask.image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    // After the menu's last draw of it and last frame's pass.
    if (mask.width != width || mask.height != height) {
        // A new scene size: the texels just past it are sampled at its edge.
        const auto transfer = vk::PipelineStageFlagBits2::eAllTransfer;
        barrier(fragment | compute, shader_read | shader_write, transfer,
                vk::AccessFlagBits2::eTransferWrite,
                mask.width == 0 ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral);
        cmdbuf.clearColorImage(mask.image, vk::ImageLayout::eGeneral,
                               vk::ClearColorValue{std::array{0.0f, 0.0f, 0.0f, 0.0f}}, range);
        barrier(transfer, vk::AccessFlagBits2::eTransferWrite, compute,
                shader_read | shader_write);
        mask.width = width;
        mask.height = height;
    } else {
        barrier(fragment | compute, shader_read | shader_write, compute,
                shader_read | shader_write);
    }

    const std::array<vk::DescriptorImageInfo, 3> image_infos = {{
        {.imageView = depth_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.sampler = options.alpha_sampler,
         .imageView = options.alpha_view,
         .imageLayout = vk::ImageLayout::eGeneral},
        {.imageView = *mask.view, .imageLayout = vk::ImageLayout::eGeneral},
    }};
    const vk::DescriptorBufferInfo alpha_table{options.alpha_table, 0, VK_WHOLE_SIZE};
    const vk::WriteDescriptorSetAccelerationStructureKHR tlas_info{
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &options.tlas,
    };
    const auto image_write = [&](u32 binding, vk::DescriptorType type, u32 info) {
        return vk::WriteDescriptorSet{.dstBinding = binding,
                                      .descriptorCount = 1,
                                      .descriptorType = type,
                                      .pImageInfo = &image_infos[info]};
    };
    const std::array writes = {
        image_write(0, vk::DescriptorType::eSampledImage, 0),
        vk::WriteDescriptorSet{.pNext = &tlas_info,
                               .dstBinding = 2,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        vk::WriteDescriptorSet{.dstBinding = 3,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &alpha_table},
        image_write(4, vk::DescriptorType::eCombinedImageSampler, 1),
        image_write(8, vk::DescriptorType::eStorageImage, 2),
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *highlight_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *highlight_pipeline_layout, 0,
                                writes);
    for (u32 stage = 0; stage < 2; ++stage) {
        push.stage = stage;
        cmdbuf.pushConstants(*highlight_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
        // The line's stage reads the mesh's pixels; the menu samples both.
        barrier(compute, shader_write, stage == 0 ? compute : fragment,
                stage == 0 ? shader_read | shader_write : shader_read);
    }

    auto& shared = BbMeshHighlight::Get();
    shared.u_max = float(width) / float(MaskWidth);
    shared.v_max = float(height) / float(MaskHeight);
    shared.shift_u = -view.jitter[0] / float(width);
    shared.shift_v = -view.jitter[1] / float(height);
    shared.view = reinterpret_cast<u64>(VkImageView(*mask.tint));
    shared.drawn_ms = BbMeshHighlight::NowMs();
}

void RtFoliage::PublishProbe(const std::array<u32, StatsWords>& s) {
    auto& settings = BbSettings::Get();
    const u32 entry = s[ProbeAt + 3] != 0 && reported_probe[0] >= 0 ? s[ProbeAt] : ~0u;
    const auto entries = cache.Entries();
    if (entry >= entries.size()) {
        settings.rt_probe_entry = -1;
        settings.rt_probe_hit_valid = 0;
        settings.rt_probe_box_valid = 0;
        return;
    }
    // Where the camera's ray met the picked mesh, and the camera (the placed lights' spot).
    for (int k = 0; k < 3; ++k) {
        settings.rt_probe_hit[k] = std::bit_cast<float>(s[ProbeAt + 4 + k]);
        settings.rt_probe_eye[k] = std::bit_cast<float>(s[ProbeAt + 7 + k]);
        settings.rt_probe_normal[k] = std::bit_cast<float>(s[ProbeAt + 10 + k]);
    }
    settings.rt_probe_hit_valid = 1;
    const auto& e = entries[entry];
    float size = 0.0f;
    for (int k = 0; k < 3; ++k) {
        size = std::max(size, e.max[k] - e.min[k]);
    }
    settings.rt_probe_entry_tris = int(e.indices / 3);
    settings.rt_probe_entry_size = size;
    settings.rt_probe_entry_kind = e.alpha_tested ? 1 : 0;
    settings.rt_probe_entry_samples = int(s[ProbeAt + 1]);
    settings.rt_probe_entry_votes = int(s[ProbeAt + 2] & 0xffffffu);
    settings.rt_probe_entry = int(entry);
    // The picked mesh's box on screen (the menu outlines it), seen from the camera the probe
    // was recorded with; none with a corner behind the camera.
    float u[8], v[8];
    const bool on_screen = BoxOnScreen(e, last_view, last_width, last_height, u, v);
    for (int c = 0; c < 8 && on_screen; ++c) {
        settings.rt_probe_box_u[c] = u[c];
        settings.rt_probe_box_v[c] = v[c];
    }
    settings.rt_probe_box_valid = on_screen ? 1 : 0;
}

void RtFoliage::ReadPhantoms() {
    const auto* counts = static_cast<const u32*>(phantoms->mapped);
    const u32 n = std::min<u32>(VoteEntries, u32(cache.Entries().size()));
    std::vector<u32> met;
    for (u32 i = 0; i < n; ++i) {
        if (counts[i] >= PhantomMinVotes) {
            met.push_back(i);
        }
    }
    const auto& settings = BbSettings::Get();
    probe_phantoms = settings.rt_probe_entry >= 0 && u32(settings.rt_probe_entry) < VoteEntries
                         ? counts[settings.rt_probe_entry]
                         : 0;
    cache.NoteNotInPicture(met, phantoms_since);
    clear_phantoms = true;
}

void RtFoliage::Report(const std::array<u32, StatsWords>& s) {
    next_report = records + 300;
    clear_stats = true;
    std::printf("RT foliage: %u frames; opaque foliage: %u cache entries decided foliage, %u not "
                "(at their 64th sample)\n",
                s[0], s[1], s[2]);
    const u32 entry = s[ProbeAt];
    const auto entries = cache.Entries();
    if (s[ProbeAt + 3] == 0 || reported_probe[0] < 0 || entry >= entries.size()) {
        return;
    }
    const auto& e = entries[entry];
    const u32 samples = s[ProbeAt + 1], foliage = s[ProbeAt + 2] & 0xffffffu;
    const char* decision = "no samples";
    if (samples != 0) {
        decision = samples >= 32 && 2 * foliage >= samples ? "foliage" : "not foliage";
    }
    std::printf("RT foliage: probe (%d, %d) entry %u vs %08x ps %08x, %u tris, %s, box (%.1f %.1f "
                "%.1f)-(%.1f %.1f %.1f): foliage votes %u of %u (%s), %u layers behind here; met in "
                "front of the game's surface %u times lately\n",
                reported_probe[0], reported_probe[1], entry, u32(e.key.shader),
                u32(e.pixel_shader), e.indices / 3, e.alpha_tested ? "alpha-tested" : "opaque",
                e.min[0], e.min[1], e.min[2], e.max[0], e.max[1], e.max[2], foliage, samples,
                decision, s[ProbeAt + 2] >> 24, probe_phantoms);
}

} // namespace Vulkan
