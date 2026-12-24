// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_baked.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "video_core/host_shaders/rt_baked_edit_comp.h"
#include "video_core/host_shaders/rt_baked_sample_comp.h"
#include "video_core/host_shaders/rt_baked_scan_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/rt_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

/// rt_baked.comp's push constants.
struct Push {
    std::array<float, 12> inv_view;
    std::array<float, 4> proj;
    std::array<float, 4> sun;       ///< w: sample stride
    std::array<float, 4> sun_scale;
    std::array<float, 2> size, jitter;
    std::array<s32, 2> grid;        ///< EDIT: x = flags
    std::array<s32, 2> probe;
};
static_assert(sizeof(Push) == 128);

/// rt_baked.comp's Sample.
struct Sample {
    float g4[3], w;
    float g5[3], mask_a;
    float mask_x, mask_y, n_l, normal_y;
    float distance, albedo[3];
    float material, class_rgb[3];
    float normal[3], normal_pad;
};
static_assert(sizeof(Sample) == 96);


constexpr s32 Stride = 8;            ///< pixels between samples
constexpr u64 SampleInterval = 120;  ///< records between grids
constexpr float DomeDistance = 1000; ///< m; the sky is drawn as a dome ~1.8 km away

constexpr vk::DescriptorSetLayoutBinding Binding(u32 binding, vk::DescriptorType type) {
    return {.binding = binding,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute};
}

float Luminance(const float* rgb) {
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

/// The p-quantile (0-1) of `values` (reordered); 0 when empty.
float Quantile(std::vector<float>& values, float p) {
    if (values.empty()) {
        return 0.0f;
    }
    const size_t k = std::min(values.size() - 1, size_t(p * float(values.size() - 1) + 0.5f));
    std::nth_element(values.begin(), values.begin() + k, values.end());
    return values[k];
}

/// Per channel medians of rgb triples.
struct Rgb {
    std::vector<float> c[3];
    size_t Count() const {
        return c[0].size();
    }
    void Add(float r, float g, float b) {
        c[0].push_back(r);
        c[1].push_back(g);
        c[2].push_back(b);
    }
    std::array<float, 3> Median() {
        return {Quantile(c[0], 0.5f), Quantile(c[1], 0.5f), Quantile(c[2], 0.5f)};
    }
};

} // namespace

RtBaked::RtBaked(const Instance& instance_, Scheduler& scheduler_,
                 VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_} {
    const auto device = instance.GetDevice();
    const auto build = [&](std::span<const vk::DescriptorSetLayoutBinding> bindings,
                           std::span<const u32> code, vk::UniqueDescriptorSetLayout& layout,
                           vk::UniquePipelineLayout& pl, vk::UniquePipeline& out) {
        layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = sizeof(Push)};
        pl = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(code, device);
        out = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *pl,
                }));
        device.destroyShaderModule(module);
    };
    using Type = vk::DescriptorType;
    const std::array sample_bindings = {
        Binding(0, Type::eSampledImage), Binding(1, Type::eSampledImage),
        Binding(2, Type::eSampledImage), Binding(3, Type::eSampledImage),
        Binding(4, Type::eSampledImage), Binding(5, Type::eStorageBuffer),
        Binding(8, Type::eSampledImage),
    };
    const std::array edit_bindings = {
        Binding(6, Type::eStorageImage),
        Binding(7, Type::eStorageImage),
    };
    build(sample_bindings, RT_BAKED_SAMPLE_COMP, sample_layout, sample_pipeline_layout,
          sample_pipeline);
    build(edit_bindings, RT_BAKED_EDIT_COMP, edit_layout, edit_pipeline_layout, edit_pipeline);
    const std::array scan_bindings = {
        Binding(0, Type::eStorageBuffer),
        Binding(1, Type::eStorageBuffer),
    };
    build(scan_bindings, RT_BAKED_SCAN_COMP, scan_layout, scan_pipeline_layout, scan_pipeline);
    ready = true;
    std::printf("RT baked: ready\n");
}

RtBaked::~RtBaked() {
    if (sun_light) {
        // Drain SCAN's writes before releasing the mapped table.
        scheduler.Finish();
        std::scoped_lock lock{Scheduler::submit_mutex};
        const auto result = instance.GetDevice().waitIdle();
        if (result != vk::Result::eSuccess) {
            std::printf("RT baked: device wait failed at shutdown (%s)\n",
                        vk::to_string(result).c_str());
        }
    }
}

bool RtBaked::Reserve(u32 count) {
    if (capacity >= count) {
        return true;
    }
    if (samples) {
        scheduler.DeferOperation([old = std::shared_ptr<RtBuffer>(std::move(samples))] {});
    }
    samples = RtBuffer::Create(instance, vk::DeviceSize(count) * sizeof(Sample), {},
                               RtBuffer::Memory::Readback);
    capacity = samples ? count : 0;
    return capacity != 0;
}

void RtBaked::Record(const GBuffer& gbuffer, VideoCore::ImageId mask_id,
                     VideoCore::ImageId depth_id, const CameraMotion::View& view,
                     std::array<float, 3> sun, std::array<float, 3> sun_scale,
                     const Options& options) {
    ++records;
    Report();
    measuring = options.measure;
    const u32 flags = (options.hide_diffuse ? 1u : 0u) | (options.hide_specular ? 2u : 0u);
    const bool measure = options.measure && !pending_tick && records >= next_sample;
    if (!ready || (!flags && !measure) || !gbuffer.g4 || !gbuffer.g5 || !depth_id) {
        return;
    }
    if (measure && (!gbuffer.albedo || !mask_id || !view.valid)) {
        return;
    }
    auto& depth = texture_cache.GetImage(depth_id);
    auto& g4 = texture_cache.GetImage(gbuffer.g4);
    auto& g5 = texture_cache.GetImage(gbuffer.g5);
    const u32 width = depth.info.size.width, height = depth.info.size.height;
    const auto depth_format = depth.info.pixel_format;
    const auto same_size = [&](const VideoCore::Image& image) {
        return image.info.size.width == width && image.info.size.height == height;
    };
    const bool storage = (g4.usage_flags & vk::ImageUsageFlagBits::eStorage) &&
                         (g5.usage_flags & vk::ImageUsageFlagBits::eStorage);
    const bool fits =
        (depth_format == vk::Format::eD32Sfloat || depth_format == vk::Format::eD32SfloatS8Uint) &&
        g4.info.pixel_format == vk::Format::eB10G11R11UfloatPack32 &&
        g5.info.pixel_format == vk::Format::eR16G16B16A16Sfloat && same_size(g4) &&
        same_size(g5) && (storage || !flags);
    if (!fits) {
        if (!warned) {
            warned = true;
            std::printf("RT baked: skipped (depth %s %ux%u, G4 %s %ux%u, G5 %s %ux%u, storage %d)\n",
                        vk::to_string(depth_format).c_str(), width, height,
                        vk::to_string(g4.info.pixel_format).c_str(), g4.info.size.width,
                        g4.info.size.height, vk::to_string(g5.info.pixel_format).c_str(),
                        g5.info.size.width, g5.info.size.height, int(storage));
        }
        return;
    }
    VideoCore::Image* albedo = measure ? &texture_cache.GetImage(gbuffer.albedo) : nullptr;
    VideoCore::Image* mask = measure ? &texture_cache.GetImage(mask_id) : nullptr;
    // Without the sun pass's image (not seen yet, another size): G-buffer 2's alpha.
    VideoCore::Image* classes = albedo;
    if (measure && gbuffer.classes) {
        auto& image = texture_cache.GetImage(gbuffer.classes);
        if (same_size(image) && !(image.info.props.is_depth)) {
            classes = &image;
        }
    }
    const s32 grid_x = s32(width) / Stride, grid_y = s32(height) / Stride;
    const u32 count = u32(grid_x * grid_y);
    if (measure && (!same_size(*albedo) || !same_size(*mask) || !Reserve(count + 1))) {
        return;
    }

    const auto device = instance.GetDevice();
    std::vector<vk::ImageView> views;
    const auto make_view = [&](VideoCore::Image& image, vk::Format format,
                               vk::ImageAspectFlags aspect, bool as_storage) {
        const vk::ImageViewUsageCreateInfo usage{
            .usage = as_storage ? vk::ImageUsageFlagBits::eStorage
                                : vk::ImageUsageFlagBits::eSampled};
        const auto v = Check(device.createImageView({
            .pNext = &usage,
            .image = vk::Image(image.backing->image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        }));
        views.push_back(v);
        return v;
    };

    const RtProfileScope profile{"RT baked"};
    scheduler.EndRendering();
    const auto read = vk::AccessFlagBits2::eShaderRead;
    const auto write = flags ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    read);
    runtime.Transit(&g4, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    read | write);
    runtime.Transit(&g5, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    read | write);
    if (measure) {
        runtime.Transit(albedo, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader, read);
        runtime.Transit(mask, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader, read);
        if (classes != albedo) {
            runtime.Transit(classes, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits2::eComputeShader, read);
        }
    }
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();

    Push push{};
    push.inv_view = view.inv_view;
    push.proj = view.proj;
    push.size = {float(width), float(height)};
    push.jitter = view.jitter;
    const float sun_length = std::sqrt(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
    const float sun_inv = sun_length > 0.0f ? 1.0f / sun_length : 0.0f;
    push.sun = {sun[0] * sun_inv, sun[1] * sun_inv, sun[2] * sun_inv, float(Stride)};
    push.sun_scale = {sun_scale[0], sun_scale[1], sun_scale[2], 0.0f};
    const auto image_write = [](u32 binding, vk::DescriptorType type,
                                const vk::DescriptorImageInfo& info) {
        return vk::WriteDescriptorSet{
            .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &info};
    };
    const auto general = [](vk::ImageView v) {
        return vk::DescriptorImageInfo{.imageView = v, .imageLayout = vk::ImageLayout::eGeneral};
    };

    if (measure) {
        const std::array<s32, 2> probe =
            options.probe_u >= 0.0f && options.probe_v >= 0.0f
                ? std::array<s32, 2>{std::min(s32(options.probe_u * width), s32(width) - 1),
                                     std::min(s32(options.probe_v * height), s32(height) - 1)}
                : std::array<s32, 2>{s32(width) / 2, s32(height) / 2};
        push.grid = {grid_x, grid_y};
        push.probe = probe;
        const auto color = vk::ImageAspectFlagBits::eColor;
        const auto depth_info = general(make_view(depth, depth_format,
                                                  vk::ImageAspectFlagBits::eDepth, false));
        const auto g4_info = general(make_view(g4, g4.info.pixel_format, color, false));
        const auto g5_info = general(make_view(g5, g5.info.pixel_format, color, false));
        const auto mask_info = general(make_view(*mask, mask->info.pixel_format, color, false));
        const auto albedo_info = general(make_view(*albedo, vk::Format::eR8G8B8A8Srgb, color,
                                                   false));
        const auto class_info = general(make_view(*classes, classes->info.pixel_format, color,
                                                  false));
        const vk::DescriptorBufferInfo samples_info{samples->buffer, 0, VK_WHOLE_SIZE};
        const std::array writes = {
            image_write(0, vk::DescriptorType::eSampledImage, depth_info),
            image_write(1, vk::DescriptorType::eSampledImage, g4_info),
            image_write(2, vk::DescriptorType::eSampledImage, g5_info),
            image_write(3, vk::DescriptorType::eSampledImage, mask_info),
            image_write(4, vk::DescriptorType::eSampledImage, albedo_info),
            vk::WriteDescriptorSet{.dstBinding = 5,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &samples_info},
            image_write(8, vk::DescriptorType::eSampledImage, class_info),
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *sample_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *sample_pipeline_layout, 0,
                                    writes);
        cmdbuf.pushConstants(*sample_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch(u32(grid_x + 7) / 8, u32(grid_y + 1 + 7) / 8, 1);
        // The edit below overwrites what the sampling read; the host reads the samples.
        const vk::MemoryBarrier2 sampled{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &sampled});
        pending_count = count;
        pending_probe = probe;
        pending_sun = {push.sun[0], push.sun[1], push.sun[2]};
        pending_scale = sun_scale;
        pending_tick = scheduler.CurrentTick();
        pending_frame = frame;
        pending_grid = {grid_x, grid_y};
        next_sample = records + SampleInterval;
    }
    if (flags) {
        const auto color = vk::ImageAspectFlagBits::eColor;
        const auto g4_info = general(make_view(g4, vk::Format::eB10G11R11UfloatPack32, color,
                                               true));
        const auto g5_info = general(make_view(g5, vk::Format::eR16G16B16A16Sfloat, color, true));
        const std::array writes = {
            image_write(6, vk::DescriptorType::eStorageImage, g4_info),
            image_write(7, vk::DescriptorType::eStorageImage, g5_info),
        };
        push.grid = {s32(flags), 0};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *edit_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *edit_pipeline_layout, 0,
                                    writes);
        cmdbuf.pushConstants(*edit_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(push), &push);
        cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
    }
    scheduler.DeferOperation([device, views] {
        for (const auto v : views) {
            device.destroyImageView(v);
        }
    });
}

vk::Buffer RtBaked::SunLight() const {
    return sun_light && scans ? sun_light->buffer : vk::Buffer{};
}

void RtBaked::NoteSunTable(const float* guest, u64 bytes, vk::Buffer buffer, u64 offset,
                           const SunScan& scan) {
    camera_light_classes = 0;
    ++sun_binds;
    sun_binds_last = sun_binds;
    const u64 classes =
        std::min<u64>(bytes / (SunTableFloats * sizeof(float)), CameraLightMaxClasses);
    const u64 table_bytes = classes * SunTableFloats * sizeof(float);
    if (measuring) {
        sun_table.assign(guest, guest + classes * SunTableFloats);
        sun_guest_nonzero = u64(std::count_if(sun_table.begin(), sun_table.end(),
                                              [](float f) { return f != 0.0f; }));
        // The first bind of the frame: copied back from the GPU (the game writes it there),
        // as the game wrote it (before the scan's edit).
        if (buffer && table_bytes && sun_binds == 1) {
            CopyTable(table_copies, buffer, offset, table_bytes,
                      256 * SunTableFloats * sizeof(float));
        }
    }
    if (ready && scan.enabled && buffer && classes) {
        ScanSunTable(buffer, offset, classes, scan);
    }
}

void RtBaked::ScanSunTable(vk::Buffer buffer, u64 offset, u64 classes, const SunScan& scan) {
    if (!sun_light) {
        sun_light = RtBuffer::Create(instance, SunLightBytes, {},
                                     RtBuffer::Memory::Readback);
        if (!sun_light) {
            return;
        }
        std::memset(sun_light->mapped, 0, SunLightBytes);
    }
    // Before the next scan overwrites it: what this one found (every ~10 s).
    if (scans >= next_scan_report) {
        next_scan_report = scans + 600;
        const auto* f = static_cast<const float*>(sun_light->mapped);
        std::printf("RT GI: sun colour (%.3f %.3f %.3f) found %d; fill removed (%.3f %.3f %.3f) "
                    "in %d classes; camera light removed (%.3f %.3f %.3f) in %d; sun specular "
                    "(%.3f %.3f %.3f) exponent %.1f\n",
                    f[0], f[1], f[2], int(f[3]), f[4], f[5], f[6], int(f[7]), f[8], f[9],
                    f[10], int(f[11]), f[12], f[13], f[14], f[15]);
    }
    ++scans;
    const u64 alignment = instance.StorageMinAlignment();
    const u64 aligned = offset / alignment * alignment;
    const u64 adjust = offset - aligned;
    if (adjust % sizeof(float) != 0) {
        return;
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const vk::DescriptorBufferInfo table_info{buffer, aligned,
                                              adjust + classes * SunTableFloats * sizeof(float)};
    const vk::DescriptorBufferInfo light_info{sun_light->buffer, 0, VK_WHOLE_SIZE};
    const std::array writes = {
        vk::WriteDescriptorSet{.dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &table_info},
        vk::WriteDescriptorSet{.dstBinding = 1,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &light_info},
    };
    Push push{};
    const float length = std::sqrt(scan.sun[0] * scan.sun[0] + scan.sun[1] * scan.sun[1] +
                                   scan.sun[2] * scan.sun[2]);
    const float inv = length > 0.0f ? 1.0f / length : 0.0f;
    push.sun = {scan.sun[0] * inv, scan.sun[1] * inv, scan.sun[2] * inv, 0.0f};
    push.grid = {s32(adjust / sizeof(float)), s32(classes)};
    push.probe = {(scan.remove_fill ? 1 : 0) | (scan.remove_camera_light ? 2 : 0), 0};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *scan_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *scan_pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*scan_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch(1, 1, 1);
    // The sun pass reads the edited table; the RT GI trace reads the sun colour.
    if (scan.main_view && !scan.remove_camera_light) {
        camera_light_classes = u32(classes);
    }
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

void RtBaked::NoteFogTable(const float* guest, u64 bytes, vk::Buffer buffer, u64 offset) {
    ++fog_binds;
    fog_binds_last = fog_binds;
    if (!measuring) {
        return;
    }
    const u64 classes = std::min<u64>(bytes / (FogTableFloats * sizeof(float)), 256);
    const u64 table_bytes = classes * FogTableFloats * sizeof(float);
    fog_guest_classes = classes;
    fog_guest_nonzero = u64(std::count_if(guest, guest + classes * FogTableFloats,
                                          [](float f) { return f != 0.0f; }));
    if (buffer && table_bytes && fog_binds == 1) {
        CopyTable(fog_copies, buffer, offset, table_bytes, 256 * FogTableFloats * sizeof(float));
    }
}

void RtBaked::CopyTable(std::array<TableCopy, 4>& ring, vk::Buffer buffer, u64 offset,
                        u64 table_bytes, u64 capacity) {
    auto& copy = ring[frame % ring.size()];
    if (copy.tick && !scheduler.IsFree(copy.tick)) {
        return; // still in flight (the GPU is far behind): keep it for its report
    }
    table_bytes = std::min(table_bytes, capacity);
    if (!copy.buffer) {
        copy.buffer = RtBuffer::Create(instance, capacity, vk::BufferUsageFlagBits::eTransferDst,
                                       RtBuffer::Memory::Readback);
        if (!copy.buffer) {
            return;
        }
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    cmdbuf.copyBuffer(buffer, copy.buffer->buffer, vk::BufferCopy{offset, 0, table_bytes});
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    copy.frame = frame;
    copy.tick = scheduler.CurrentTick();
    copy.bytes = table_bytes;
}

void RtBaked::Report() {
    if (!pending_tick || !scheduler.IsFree(pending_tick)) {
        return;
    }
    // The GPU table of the sampled frame (the sun pass may come after the ambient pass).
    const TableCopy* gpu_table = nullptr;
    for (const auto& copy : table_copies) {
        if (copy.tick && copy.frame == pending_frame) {
            if (!scheduler.IsFree(copy.tick)) {
                return;
            }
            gpu_table = &copy;
        }
    }
    // The fog table of the same frame (the final combine comes after the ambient pass).
    const TableCopy* fog_table = nullptr;
    for (const auto& copy : fog_copies) {
        if (copy.tick && copy.frame == pending_frame) {
            if (!scheduler.IsFree(copy.tick)) {
                return;
            }
            fog_table = &copy;
        }
    }
    pending_tick = 0;
    std::vector<Sample> s(pending_count + 1);
    std::memcpy(s.data(), samples->mapped, s.size() * sizeof(Sample));
    const Sample probe = s.back();
    s.pop_back();
    const auto& c = pending_scale;

    u32 no_depth = 0;
    std::map<u32, u32> classes; // material class: surface samples
    std::map<u32, std::vector<float>> distances; // material class: sample distances (m)
    Rgb dome_g4, dome_albedo;
    std::vector<float> g4_lum, w_values, spec_lum, mask_x, mask_y;
    u32 surfaces = 0, sun_share = 0;
    Rgb sun_rgb;                       // G4 w c / n.l, sun-lit
    std::vector<float> sun_lum, sun_lum_raw, by_nl[3];
    Rgb indirect[3];                   // G4 (1 - w c): normal up, side, down
    for (const Sample& p : s) {
        if (p.distance <= 0.0f) {
            ++no_depth;
            continue;
        }
        if (p.distance >= DomeDistance) {
            dome_g4.Add(p.g4[0], p.g4[1], p.g4[2]);
            dome_albedo.Add(p.albedo[0], p.albedo[1], p.albedo[2]);
            continue;
        }
        ++surfaces;
        ++classes[u32(p.material)];
        distances[u32(p.material)].push_back(p.distance);
        g4_lum.push_back(Luminance(p.g4));
        spec_lum.push_back(Luminance(p.g5));
        mask_x.push_back(p.mask_x);
        mask_y.push_back(p.mask_y);
        if (p.w > 0.1f) {
            ++sun_share;
            w_values.push_back(p.w);
        }
        const float in[3] = {p.g4[0] * (1.0f - p.w * c[0]), p.g4[1] * (1.0f - p.w * c[1]),
                             p.g4[2] * (1.0f - p.w * c[2])};
        const int facing = p.normal_y > 0.7f ? 0 : p.normal_y < -0.7f ? 2 : 1;
        indirect[facing].Add(in[0], in[1], in[2]);
        if (p.mask_a > 0.95f && p.w > 0.1f && p.n_l > 0.25f) {
            const float e[3] = {p.g4[0] * p.w * c[0], p.g4[1] * p.w * c[1],
                                p.g4[2] * p.w * c[2]};
            sun_rgb.Add(e[0] / p.n_l, e[1] / p.n_l, e[2] / p.n_l);
            sun_lum.push_back(Luminance(e) / p.n_l);
            sun_lum_raw.push_back(Luminance(e));
            by_nl[p.n_l < 0.5f ? 0 : p.n_l < 0.75f ? 1 : 2].push_back(Luminance(e) / p.n_l);
        }
    }
    const auto& sun = pending_sun;
    std::printf("RT baked: sun (%.3f %.3f %.3f), c (%.3f %.3f %.3f); %zu samples: %u surfaces, "
                "%u without depth, %zu on the sky dome\n",
                sun[0], sun[1], sun[2], c[0], c[1], c[2], s.size(), surfaces, no_depth,
                dome_g4.Count());
    std::printf("RT baked: G4 lum P10/50/90 %.3f %.3f %.3f; sun share w > 0.1 on %.0f%% of "
                "surfaces (median w %.2f); baked specular lum P50/90 %.3f %.3f; mask.x P50 %.2f, "
                "mask.y P50 %.2f\n",
                Quantile(g4_lum, 0.1f), Quantile(g4_lum, 0.5f), Quantile(g4_lum, 0.9f),
                surfaces ? 100.0f * float(sun_share) / float(surfaces) : 0.0f,
                Quantile(w_values, 0.5f), Quantile(spec_lum, 0.5f), Quantile(spec_lum, 0.9f),
                Quantile(mask_x, 0.5f), Quantile(mask_y, 0.5f));
    const auto sun_median = sun_rgb.Median();
    std::printf("RT baked: sun-lit %zu: E = G4 w c / n.l median (%.3f %.3f %.3f), lum P10/50/90 "
                "%.3f %.3f %.3f; without / n.l P10/50/90 %.3f %.3f %.3f; by n.l <0.5 %.3f (%zu), "
                "<0.75 %.3f (%zu), >=0.75 %.3f (%zu)\n",
                sun_rgb.Count(), sun_median[0], sun_median[1], sun_median[2],
                Quantile(sun_lum, 0.1f), Quantile(sun_lum, 0.5f), Quantile(sun_lum, 0.9f),
                Quantile(sun_lum_raw, 0.1f), Quantile(sun_lum_raw, 0.5f),
                Quantile(sun_lum_raw, 0.9f), Quantile(by_nl[0], 0.5f), by_nl[0].size(),
                Quantile(by_nl[1], 0.5f), by_nl[1].size(), Quantile(by_nl[2], 0.5f),
                by_nl[2].size());
    const auto up = indirect[0].Median(), side = indirect[1].Median(),
               down = indirect[2].Median();
    std::printf("RT baked: rest G4 (1 - w c) median: facing up %zu (%.3f %.3f %.3f), side %zu "
                "(%.3f %.3f %.3f), down %zu (%.3f %.3f %.3f)\n",
                indirect[0].Count(), up[0], up[1], up[2], indirect[1].Count(), side[0], side[1],
                side[2], indirect[2].Count(), down[0], down[1], down[2]);
    if (dome_g4.Count()) {
        const auto g = dome_g4.Median(), a = dome_albedo.Median();
        std::printf("RT baked: sky dome median G4 (%.3f %.3f %.3f), albedo (%.3f %.3f %.3f)\n",
                    g[0], g[1], g[2], a[0], a[1], a[2]);
    }
    const Sample& p = probe;
    std::printf("RT baked: probe (%d, %d) %.2f m, n.l %.2f, normal y %.2f: G4 (%.3f %.3f %.3f) w "
                "%.2f, specular (%.3f %.3f %.3f), mask (%.2f %.2f a %.2f), albedo (%.3f %.3f "
                "%.3f), class %u (rgb %.3f %.3f %.3f)\n",
                pending_probe[0], pending_probe[1], p.distance, p.n_l, p.normal_y, p.g4[0],
                p.g4[1], p.g4[2], p.w, p.g5[0], p.g5[1], p.g5[2], p.mask_x, p.mask_y, p.mask_a,
                p.albedo[0], p.albedo[1], p.albedo[2], u32(p.material), p.class_rgb[0],
                p.class_rgb[1], p.class_rgb[2]);

    // The sun pass's lights for the material classes on screen. Per class 18 vec4: 0-3 light
    // directions (world, toward the light), 4-7 their diffuse colours, 8-11 specular colours,
    // 16.xy whether lights 3 and 4 are on, 17 factors (x: the mask.x term of light 2). Each
    // class is logged again only when it changes.
    std::string line = "RT baked: material classes (share of surfaces):";
    for (const auto& [id, n] : classes) {
        char item[48];
        std::snprintf(item, sizeof(item), " %u %.1f%%", id,
                      100.0f * float(n) / float(std::max(surfaces, 1u)));
        line += item;
    }
    const u64 guest_classes = sun_table.size() / SunTableFloats;
    if (gpu_table) {
        const auto* f = static_cast<const float*>(gpu_table->buffer->mapped);
        sun_table.assign(f, f + gpu_table->bytes / sizeof(float));
    }
    const u64 gpu_nonzero = gpu_table ? u64(std::count_if(sun_table.begin(), sun_table.end(),
                                                          [](float v) { return v != 0.0f; }))
                                      : 0;
    std::printf("%s; sun table %llu classes: guest %llu nonzero floats, GPU copy %s (%llu nonzero); "
                "sun pass binds a frame %u\n",
                line.c_str(), (unsigned long long)guest_classes,
                (unsigned long long)sun_guest_nonzero, gpu_table ? "of the frame" : "missing",
                (unsigned long long)gpu_nonzero, sun_binds_last);
    for (const auto& [id, n] : classes) {
        if (u64(id + 1) * SunTableFloats > sun_table.size() || n * 200 < surfaces) {
            continue; // not in the table, or under 0.5% of the surfaces
        }
        const float* e = sun_table.data() + id * SunTableFloats;
        std::vector<float> entry(e, e + SunTableFloats);
        auto& last = logged_classes[id];
        if (last == entry) {
            continue;
        }
        last = entry;
        u32 flags[2];
        std::memcpy(flags, e + 64, sizeof(flags));
        std::printf("RT baked: class %u: lights 3/4 on %u %u, factors (%.3f %.3f %.3f %.3f)\n", id,
                    flags[0], flags[1], e[68], e[69], e[70], e[71]);
        for (int l = 0; l < 4; ++l) {
            const float* dir = e + l * 4;
            const float* diffuse = e + (4 + l) * 4;
            const float* specular = e + (8 + l) * 4;
            const float* extra = e + (12 + l) * 4;
            std::printf("RT baked: class %u light %d: dir (%.3f %.3f %.3f w %.3f), diffuse (%.3f "
                        "%.3f %.3f %.3f), specular (%.3f %.3f %.3f %.3f), v%d (%.3f %.3f %.3f "
                        "%.3f)\n",
                        id, l + 1, dir[0], dir[1], dir[2], dir[3], diffuse[0], diffuse[1],
                        diffuse[2], diffuse[3], specular[0], specular[1], specular[2], specular[3],
                        12 + l, extra[0], extra[1], extra[2], extra[3]);
        }
    }
    std::map<u32, float> class_distance; // median distance (m) of each class's samples
    for (auto& [id, d] : distances) {
        class_distance[id] = Quantile(d, 0.5f);
    }
    ReportFog(fog_table, classes, surfaces, class_distance);
}

void RtBaked::ReportFog(const TableCopy* copy, const std::map<u32, u32>& classes, u32 surfaces,
                        const std::map<u32, float>& class_distance) {
    std::vector<float> table;
    if (copy) {
        const auto* f = static_cast<const float*>(copy->buffer->mapped);
        table.assign(f, f + copy->bytes / sizeof(float));
    }
    const u64 gpu_nonzero =
        u64(std::count_if(table.begin(), table.end(), [](float v) { return v != 0.0f; }));
    std::printf("RT fog: table %llu classes: guest %llu nonzero floats, GPU copy %s (%llu "
                "nonzero); final combine binds a frame %u\n",
                (unsigned long long)fog_guest_classes, (unsigned long long)fog_guest_nonzero,
                copy ? "of the frame" : "missing", (unsigned long long)gpu_nonzero,
                fog_binds_last);
    // 32e47788: distance fog x (1 - 2^(-(d - start) density)) over the horizontal distance
    // (taken here as the full distance), then height fog x saturate(rate (y + offset - height)).
    for (const auto& [id, n] : classes) {
        if (u64(id + 1) * FogTableFloats > table.size() || n * 200 < surfaces) {
            continue; // not in the table, or under 0.5% of the surfaces
        }
        const float* e = table.data() + u64(id) * FogTableFloats;
        const float* colour = e + 4;
        const float* dist = e + 8;
        const float* height = e + 12;
        const float* height_colour = e + 16;
        const auto it = class_distance.find(id);
        const float d = it != class_distance.end() ? it->second : 0.0f;
        const float amount =
            std::clamp(dist[0] * (1.0f - std::exp2(-(d - dist[1]) * dist[2])), 0.0f, 1.0f);
        std::printf("RT fog: class %u %.1f%% at median %.1f m: distance fog %.3f there (amount "
                    "%.3f start %.2f density %.4f, colour %.3f %.3f %.3f lum blend %.2f); height "
                    "fog amount %.3f height %.2f rate %.4f offset %.2f, colour %.3f %.3f %.3f "
                    "lum blend %.2f\n",
                    id, 100.0f * float(n) / float(std::max(surfaces, 1u)), d, amount, dist[0],
                    dist[1], dist[2], colour[0], colour[1], colour[2], colour[3], height[0],
                    height[1], height[2], height[3], height_colour[0], height_colour[1],
                    height_colour[2], height_colour[3]);
        std::vector<float> entry(e, e + FogTableFloats);
        auto& last = logged_fog[id];
        if (last == entry) {
            continue;
        }
        last = entry;
        for (int r = 0; r < 6; ++r) {
            const float* v = e + r * 4;
            std::printf("RT fog: class %u row %d (%.4f %.4f %.4f %.4f)\n", id, r, v[0], v[1], v[2],
                        v[3]);
        }
    }
}

} // namespace Vulkan
