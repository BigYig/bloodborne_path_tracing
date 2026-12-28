// SPDX-License-Identifier: GPL-2.0-or-later
#ifdef BB_NRD

#include "video_core/renderer_vulkan/rt_nrd_diffuse.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>
#include <NRD.h>

#include "video_core/host_shaders/rt_bounce_path_nrd_adaptive_comp.h"
#include "video_core/host_shaders/rt_bounce_path_nrd_adaptive_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_path_nrd_comp.h"
#include "video_core/host_shaders/rt_bounce_path_nrd_probe_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_final_nrd_comp.h"
#include "video_core/host_shaders/rt_bounce_reflect_nrd_comp.h"
#include "video_core/host_shaders/rt_nrd_prepare_comp.h"
#include "video_core/host_shaders/rt_nrd_resolve_comp.h"
#include "video_core/host_shaders/rt_nrd_spec_prepare_comp.h"
#include "video_core/host_shaders/rt_nrd_spec_resolve_comp.h"

namespace Vulkan {
namespace {
using Type = vk::DescriptorType;
using Resource = nrd::ResourceType;
using Word = std::uint32_t;
constexpr Word DirectionalDetail = 4u;

vk::UniquePipeline MakePipeline(vk::Device device, vk::PipelineLayout layout,
                                std::span<const Word> code) {
    auto module = device.createShaderModuleUnique({.codeSize = code.size_bytes(),
                                                   .pCode = code.data()});
    if (module.result != vk::Result::eSuccess) {
        return {};
    }
    auto result = device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = *module.value,
                          .pName = "main"},
                .layout = layout,
            });
    if (result.result != vk::Result::eSuccess) {
        return {};
    }
    return std::move(result.value);
}

// DXC emits byte arrays. Give Vulkan aligned words even on hosts that pack those arrays.
template <std::size_t Size>
vk::UniquePipeline Adapter(vk::Device device, vk::PipelineLayout layout,
                           const unsigned char (&bytes)[Size]) {
    static_assert(Size % 4 == 0);
    std::vector<Word> code(Size / 4);
    std::memcpy(code.data(), bytes, Size);
    return MakePipeline(device, layout, code);
}

void Sync(vk::CommandBuffer cmd) {
    constexpr auto access = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = access,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = access,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

// NRD takes unjittered column-major matrices. The viewport shifts the picture, so the
// sample location within a pixel moves in the opposite direction.
void Camera(float* view, float* proj, float* jitter, const std::array<float, 12>& v,
            const std::array<float, 4>& p, const std::array<float, 2>& j) {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 3; ++r) {
            view[4 * c + r] = v[4 * r + c];
        }
    }
    view[15] = 1.0f;
    proj[0] = p[0];
    proj[5] = p[1];
    proj[10] = p[2];
    proj[11] = 1.0f;
    proj[14] = p[3];
    jitter[0] = -j[0];
    jitter[1] = -j[1];
}

void CellCamera(float* proj, float* jitter, vk::Extent2D scene, vk::Extent2D cells) {
    // Map full-resolution pixel centers at (2c + 0.5) to cell centers at (c + 0.5).
    // Keep the fixed offset in the projection so only temporal jitter enters NRD's jitter delta.
    const float width = 2.0f * cells.width;
    const float height = 2.0f * cells.height;
    proj[0] *= scene.width / width;
    proj[5] *= scene.height / height;
    proj[8] = (scene.width + 1.0f - width) / width;
    proj[9] = (height - scene.height - 1.0f) / height;
    jitter[0] *= 0.5f;
    jitter[1] *= 0.5f;
}
} // namespace

RtNrdPass::RtNrdPass(vk::PhysicalDevice physical, vk::Device device_,
                     VmaAllocator_T* allocator, vk::Extent2D extent_, bool half_,
                     NrdSignal signal_)
    : device{device_}, extent{extent_}, half{half_ && signal_ == NrdSignal::Diffuse},
      signal{signal_}, nrd_backend{physical, device_, allocator, half, signal} {}

bool RtNrdPass::Initialize() {
    std::array<vk::DescriptorSetLayoutBinding, 16> bindings{};
    for (Word i = 0; i < bindings.size(); ++i) {
        const bool sampled = (i >= 1 && i <= 3) || (i >= 11 && i != 13);
        const auto type = (i >= 6 && i <= 10) ? Type::eStorageImage
                         : sampled ? Type::eSampledImage : Type::eStorageBuffer;
        bindings[i] = {.binding = i,
                       .descriptorType = type,
                       .descriptorCount = 1,
                       .stageFlags = vk::ShaderStageFlagBits::eCompute};
    }
    auto ds = device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = Word(bindings.size()),
        .pBindings = bindings.data(),
    });
    if (ds.result != vk::Result::eSuccess) {
        return false;
    }
    descriptors = std::move(ds.value);
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(Word)};
    auto pl = device.createPipelineLayoutUnique({.setLayoutCount = 1,
                                                 .pSetLayouts = &*descriptors,
                                                 .pushConstantRangeCount = 1,
                                                 .pPushConstantRanges = &range});
    if (pl.result != vk::Result::eSuccess) {
        return false;
    }
    layout = std::move(pl.value);
    if (signal == NrdSignal::Specular) {
        prepare = Adapter(device, *layout, RT_NRD_SPEC_PREPARE_COMP);
        resolve = Adapter(device, *layout, RT_NRD_SPEC_RESOLVE_COMP);
    } else {
        prepare = Adapter(device, *layout, RT_NRD_PREPARE_COMP);
        resolve = Adapter(device, *layout, RT_NRD_RESOLVE_COMP);
    }
    return prepare && resolve;
}

bool RtNrdPass::Prepare(vk::CommandBuffer cmd) {
    if (Error() || !nrd_backend.Prepare(cmd, extent.width, extent.height)) {
        return false;
    }
    if (!prepare && !Initialize()) {
        error = "Could not create NRD input and output pipelines.";
        return false;
    }
    return true;
}

vk::Pipeline RtNrdPass::Trace(vk::PipelineLayout path_layout, bool probe) {
    if (signal != NrdSignal::Diffuse) {
        return {};
    }
    auto& pipeline = probe ? trace_probe : trace;
    if (!pipeline && !Error()) {
        const std::span<const Word> shader = probe
            ? std::span<const Word>{RT_BOUNCE_PATH_NRD_PROBE_COMP}
            : std::span<const Word>{RT_BOUNCE_PATH_NRD_COMP};
        pipeline = MakePipeline(device, path_layout, shader);
        if (!pipeline) {
            error = "Could not create the NRD path tracing pipeline.";
        }
    }
    return pipeline ? *pipeline : vk::Pipeline{};
}

vk::Pipeline RtNrdPass::AdaptiveTrace(vk::PipelineLayout path_layout, bool probe,
                                     std::uint32_t frame_index,
                                     std::array<vk::ImageView, 4>& history) {
    if (signal != NrdSignal::Diffuse || Error() || adaptive_trace_failed || !has_history ||
        next_frame != frame_index) {
        return {};
    }
    const std::array views{
        nrd_backend.View(Resource::IN_VIEWZ),
        nrd_backend.View(Resource::IN_NORMAL_ROUGHNESS),
        nrd_backend.View(Resource::OUT_DIFF_SH0),
        nrd_backend.View(Resource::OUT_DIFF_SH1),
    };
    if (std::ranges::any_of(views, [](vk::ImageView view) { return !view; })) {
        return {};
    }
    auto& pipeline = probe ? adaptive_trace_probe : adaptive_trace;
    if (!pipeline) {
        const std::span<const Word> shader = probe
            ? std::span<const Word>{RT_BOUNCE_PATH_NRD_ADAPTIVE_PROBE_COMP}
            : std::span<const Word>{RT_BOUNCE_PATH_NRD_ADAPTIVE_COMP};
        pipeline = MakePipeline(device, path_layout, shader);
        if (!pipeline) {
            // Keep normal tracing and denoising available if this optional variant fails.
            adaptive_trace_failed = true;
            return {};
        }
    }
    history = views;
    return *pipeline;
}

vk::Pipeline RtNrdPass::Reflect(vk::PipelineLayout reflection_layout, bool final_pass) {
    if (signal != NrdSignal::Specular || Error()) {
        return {};
    }
    auto& pipeline = final_pass ? reflect_final : reflect;
    if (!pipeline) {
        const std::span<const Word> shader = final_pass
            ? std::span<const Word>{RT_BOUNCE_REFLECT_FINAL_NRD_COMP}
            : std::span<const Word>{RT_BOUNCE_REFLECT_NRD_COMP};
        pipeline = MakePipeline(device, reflection_layout, shader);
        if (!pipeline) {
            error = "Could not create the NRD reflection pipeline.";
        }
    }
    return pipeline ? *pipeline : vk::Pipeline{};
}

bool RtNrdPass::Apply(vk::CommandBuffer cmd, const Inputs& in) {
    if (!prepare || !resolve || Error()) {
        return false;
    }
    const bool specular = signal == NrdSignal::Specular;
    if (specular && (!in.scene_extent.width || !in.scene_extent.height ||
                     extent.width != (in.scene_extent.width + 1) / 2 ||
                     extent.height != (in.scene_extent.height + 1) / 2)) {
        error = "NRD reflection cells do not match the scene extent.";
        return false;
    }
    const auto image = [](vk::ImageView view) {
        return vk::DescriptorImageInfo{.imageView = view, .imageLayout = vk::ImageLayout::eGeneral};
    };
    const auto storage = [](Word binding, const vk::DescriptorBufferInfo& buffer) {
        return vk::WriteDescriptorSet{.dstBinding = binding, .descriptorCount = 1,
                                      .descriptorType = Type::eStorageBuffer, .pBufferInfo = &buffer};
    };
    const auto texture = [](Word binding, const vk::DescriptorImageInfo& info,
                            Type type = Type::eSampledImage) {
        return vk::WriteDescriptorSet{.dstBinding = binding, .descriptorCount = 1,
                                      .descriptorType = type, .pImageInfo = &info};
    };
    const Word controls = Word(in.has_motion) | (half ? 2u : 0u);
    const auto dispatch = [&](vk::Pipeline pipeline, std::span<const vk::WriteDescriptorSet> writes,
                              Word pass_controls) {
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes);
        cmd.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(Word), &pass_controls);
        cmd.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        Sync(cmd);
    };

    const auto depth = image(in.depth), normals = image(in.normals), motion = image(in.object_motion);
    const auto mv = image(nrd_backend.View(Resource::IN_MV));
    const auto normal = image(nrd_backend.View(Resource::IN_NORMAL_ROUGHNESS));
    const auto z = image(nrd_backend.View(Resource::IN_VIEWZ));
    const auto sh0 = image(nrd_backend.View(specular ? Resource::IN_SPEC_SH0 : Resource::IN_DIFF_SH0));
    const auto sh1 = image(nrd_backend.View(specular ? Resource::IN_SPEC_SH1 : Resource::IN_DIFF_SH1));
    const std::array inputs = {storage(0, in.frame), texture(1, depth), texture(2, normals),
                               texture(3, motion), storage(4, in.guide), storage(5, in.raw),
                               texture(6, mv, Type::eStorageImage), texture(7, normal, Type::eStorageImage),
                               texture(8, z, Type::eStorageImage), texture(9, sh0, Type::eStorageImage),
                               texture(10, sh1, Type::eStorageImage)};
    dispatch(*prepare, inputs, controls);

    nrd::CommonSettings settings{};
    const bool reset = in.reset || !has_history || next_frame != in.frame_index ||
                       (specular && last_scene_extent != in.scene_extent);
    Camera(settings.worldToViewMatrix, settings.viewToClipMatrix, settings.cameraJitter,
           in.view, in.proj, in.jitter);
    Camera(settings.worldToViewMatrixPrev, settings.viewToClipMatrixPrev, settings.cameraJitterPrev,
           reset ? in.view : in.prev_view, reset ? in.proj : in.prev_proj,
           reset ? in.jitter : in.prev_jitter);
    if (specular) {
        CellCamera(settings.viewToClipMatrix, settings.cameraJitter, in.scene_extent, extent);
        CellCamera(settings.viewToClipMatrixPrev, settings.cameraJitterPrev, in.scene_extent, extent);
    }
    for (auto size : {settings.resourceSize, settings.resourceSizePrev,
                      settings.rectSize, settings.rectSizePrev}) {
        size[0] = static_cast<std::uint16_t>(extent.width);
        size[1] = static_cast<std::uint16_t>(extent.height);
    }
    settings.motionVectorScale[0] = 1.0f / extent.width;
    settings.motionVectorScale[1] = 1.0f / extent.height;
    settings.denoisingRange = 10000.0f;
    settings.frameIndex = in.frame_index;
    settings.accumulationMode = reset ? nrd::AccumulationMode::CLEAR_AND_RESTART
                                      : nrd::AccumulationMode::CONTINUE;
    if (!nrd_backend.Run(cmd, settings, !specular && in.narrow_prepass)) {
        has_history = false;
        return false;
    }
    Sync(cmd);
    const auto out0 = image(nrd_backend.View(specular ? Resource::OUT_SPEC_SH0 : Resource::OUT_DIFF_SH0));
    const auto out1 = image(nrd_backend.View(specular ? Resource::OUT_SPEC_SH1 : Resource::OUT_DIFF_SH1));
    if (specular) {
        // Reflection resolve writes back to the buffer that prepare used as its guide.
        const std::array outputs = {storage(0, in.frame), texture(11, out0), texture(12, out1),
                                    storage(13, in.filtered), texture(14, normal), texture(15, z)};
        dispatch(*resolve, outputs, controls);
        last_scene_extent = in.scene_extent;
    } else {
        // Reuse the prepared guides for the directional resolve's neighborhood.
        const std::array outputs = {storage(0, in.frame), texture(1, depth), texture(2, normals),
                                    storage(4, in.guide), texture(11, out0), texture(12, out1),
                                    storage(13, in.filtered), texture(14, normal), texture(15, z)};
        dispatch(*resolve, outputs, controls | (in.directional_detail ? DirectionalDetail : 0u));
    }
    has_history = true;
    next_frame = in.frame_index + 1;
    return true;
}

} // namespace Vulkan
#endif
