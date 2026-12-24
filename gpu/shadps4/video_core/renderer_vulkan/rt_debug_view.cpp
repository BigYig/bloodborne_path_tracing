// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_debug_view.h"

#include <cstdio>
#include <cstring>

#include "video_core/host_shaders/rt_depth_debug_comp.h"
#include "video_core/renderer_vulkan/rt_accel.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_geometry_cache.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

struct PushConstants {
    std::array<float, 12> inv_view;
    std::array<float, 4> proj;
    std::array<float, 2> scene_size;
    std::array<float, 2> frame_size;
    std::array<float, 2> jitter;
    float opacity;
    float unused;
    std::array<float, 2> probe; ///< probed pixel of the frame
};

} // namespace

RtDebugView::RtDebugView(const Instance& instance_, Scheduler& scheduler_,
                         VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                         const RtGeometryCache& cache_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, cache{cache_} {
    probe = RtBuffer::Create(instance, 32, {}, RtBuffer::Memory::Readback);
    const auto device = instance.GetDevice();
    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings = {{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 2,
         .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 3,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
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
                                      .size = sizeof(PushConstants)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(RT_DEPTH_DEBUG_COMP, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
}

RtDebugView::~RtDebugView() = default;

void RtDebugView::Record(VideoCore::ImageId frame, VideoCore::ImageId depth_id,
                         const CameraMotion::View& view, std::array<u32, 2> render_size,
                         vk::AccelerationStructureKHR tlas, std::array<float, 2> probe_at) {
    if (!frame || !depth_id || !view.valid || !tlas || !probe) {
        // "Show RT geometry" draws nothing then: say why, once per reason.
        const u32 reason = (!frame ? 1u : 0u) | (!depth_id ? 2u : 0u) | (!view.valid ? 4u : 0u) |
                           (!tlas ? 8u : 0u) | (!probe ? 16u : 0u);
        if ((skipped_reasons & reason) != reason) {
            skipped_reasons |= reason;
            std::printf("RT debug: view skipped:%s%s%s%s%s\n", !frame ? " no frame" : "",
                        !depth_id ? " no scene depth" : "", !view.valid ? " no camera" : "",
                        !tlas ? " no TLAS" : "", !probe ? " no probe buffer" : "");
        }
        return;
    }
    ReportProbe();
    auto& depth = texture_cache.GetImage(depth_id);
    auto& color = texture_cache.GetImage(frame);
    const auto depth_format = depth.info.pixel_format;
    if ((depth_format != vk::Format::eD32Sfloat && depth_format != vk::Format::eD32SfloatS8Uint) ||
        color.info.pixel_format != vk::Format::eR8G8B8A8Unorm ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        if (!warned) {
            warned = true;
            std::printf("RT debug: view skipped (depth %s, frame %s %ux%u, storage %d)\n",
                        vk::to_string(depth_format).c_str(),
                        vk::to_string(color.info.pixel_format).c_str(), color.info.size.width,
                        color.info.size.height,
                        int(bool(color.usage_flags & vk::ImageUsageFlagBits::eStorage)));
        }
        return;
    }
    if (!drawn_logged) {
        drawn_logged = true;
        std::printf("RT debug: view drawn into the frame (%s %ux%u)\n",
                    vk::to_string(color.info.pixel_format).c_str(), color.info.size.width,
                    color.info.size.height);
    }
    const auto device = instance.GetDevice();
    const auto depth_view = Check(device.createImageView({
        .image = vk::Image(depth.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = depth_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
    }));
    const auto color_view = Check(device.createImageView({
        .image = vk::Image(color.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    const RtProfileScope profile{"RT debug view"};
    scheduler.EndRendering();
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    runtime.FlushBarriers();

    const std::array<float, 2> scene_size =
        render_size[0] && render_size[1]
            ? std::array<float, 2>{float(render_size[0]), float(render_size[1])}
            : std::array<float, 2>{float(depth.info.size.width), float(depth.info.size.height)};
    const PushConstants push{
        .inv_view = view.inv_view,
        .proj = view.proj,
        .scene_size = scene_size,
        .frame_size = {float(color.info.size.width), float(color.info.size.height)},
        .jitter = view.jitter,
        .opacity = 0.65f,
        .probe = probe_at[0] >= 0.0f && probe_at[1] >= 0.0f
                     ? std::array<float, 2>{std::floor(probe_at[0] * color.info.size.width),
                                            std::floor(probe_at[1] * color.info.size.height)}
                     : std::array<float, 2>{float(color.info.size.width / 2),
                                            float(color.info.size.height / 2)},
    };
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo color_info{.imageView = color_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::WriteDescriptorSetAccelerationStructureKHR tlas_info{
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo probe_info{probe->buffer, 0, 32};
    const std::array<vk::WriteDescriptorSet, 4> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &color_info},
        {.pNext = &tlas_info,
         .dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        {.dstBinding = 3,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &probe_info},
    }};
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    cmdbuf.dispatch((color.info.size.width + 7) / 8, (color.info.size.height + 7) / 8, 1);
    probe_tick = scheduler.CurrentTick();

    scheduler.DeferOperation([device, depth_view, color_view] {
        device.destroyImageView(depth_view);
        device.destroyImageView(color_view);
    });
}

// Once per ~second: what the centre ray hit, with the cache entry's diagnostics.
void RtDebugView::ReportProbe() {
    if (++records % 60 == 0 && !report_tick) {
        report_tick = probe_tick;
    }
    if (!report_tick || !scheduler.IsFree(report_tick)) {
        return;
    }
    report_tick = 0;
    struct Probe {
        u32 entry;
        float t, surface;
        u32 sky;
        u32 alpha_entry;
        float alpha_t;
    } p;
    std::memcpy(&p, probe->mapped, sizeof(p));
    const auto entries = cache.Entries();
    if (p.alpha_entry < entries.size()) {
        const auto& a = entries[p.alpha_entry];
        std::printf("RT probe: alpha-tested entry %u at %.2f m (vs %08x, %u tris, created @%llu)\n",
                    p.alpha_entry, p.alpha_t, u32(a.key.shader), a.indices / 3,
                    (unsigned long long)a.created_frame);
    }
    if (p.entry == RtAccel::DynamicCustomIndex) {
        std::printf("RT probe: animated mesh (dynamic BLAS) hit at %.2f m, surface %.2f m "
                    "(error %+.2f)\n",
                    p.t, p.surface, p.t - p.surface);
        return;
    }
    if (p.entry == ~0u || p.entry >= entries.size()) {
        std::printf("RT probe: no hit, surface %.2f m%s\n", p.surface, p.sky ? " (sky)" : "");
        return;
    }
    const auto& e = entries[p.entry];
    std::printf("RT probe: entry %u hit at %.2f m, surface %.2f m%s (error %+.2f); vs %08x ps "
                "%08x geo %08x idx %llx, %u tris, %s, created @%llu, largest VS buffer %u, box "
                "(%.1f %.1f %.1f)-(%.1f %.1f %.1f), capture camera (%.1f %.1f %.1f)\n",
                p.entry, p.t, p.surface, p.sky ? " (sky)" : "", p.sky ? 0.0f : p.t - p.surface,
                u32(e.key.shader), u32(e.pixel_shader), u32(e.key.geometry),
                (unsigned long long)e.key.indices,
                e.indices / 3, e.alpha_tested ? "alpha-tested" : "opaque",
                (unsigned long long)e.created_frame, e.largest_buffer, e.min[0], e.min[1],
                e.min[2], e.max[0], e.max[1], e.max[2], e.capture_camera[0],
                e.capture_camera[1], e.capture_camera[2]);
}

} // namespace Vulkan
