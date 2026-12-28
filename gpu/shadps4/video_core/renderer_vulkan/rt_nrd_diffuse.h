// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifdef BB_NRD
#include <array>
#include "video_core/renderer_vulkan/rt_nrd.h"

namespace Vulkan {

// One instance per render extent. All command buffers using it must finish before destruction.
class RtNrdPass {
public:
    struct Inputs {
        vk::DescriptorBufferInfo frame, guide, raw, filtered;
        vk::ImageView depth, normals, object_motion;
        bool has_motion;
        const std::array<float, 12>& view;
        const std::array<float, 4>& proj;
        const std::array<float, 2>& jitter;
        const std::array<float, 12>& prev_view;
        const std::array<float, 4>& prev_proj;
        const std::array<float, 2>& prev_jitter;
        std::uint32_t frame_index;
        bool reset;
        bool narrow_prepass = false;
        bool directional_detail = false;
        vk::Extent2D scene_extent{};
    };

    RtNrdPass(vk::PhysicalDevice physical, vk::Device device, VmaAllocator_T* allocator,
              vk::Extent2D extent, bool half = false, NrdSignal signal = NrdSignal::Diffuse);
    bool Prepare(vk::CommandBuffer cmd);
    bool Apply(vk::CommandBuffer cmd, const Inputs& inputs);
    vk::Pipeline Trace(vk::PipelineLayout layout, bool probe);
    // Read the last diffuse dispatch's guides and SH outputs before Apply replaces them.
    vk::Pipeline AdaptiveTrace(vk::PipelineLayout layout, bool probe, std::uint32_t frame_index,
                               std::array<vk::ImageView, 4>& history);
    vk::Pipeline Reflect(vk::PipelineLayout layout, bool final_pass);
    vk::Extent2D Extent() const { return extent; }
    bool HalfRate() const { return half; }
    const char* Error() const { return error ? error : nrd_backend.Error(); }

private:
    bool Initialize();
    const vk::Device device;
    const vk::Extent2D extent;
    const bool half;
    const NrdSignal signal;
    RtNrd nrd_backend;
    vk::UniqueDescriptorSetLayout descriptors;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline prepare, resolve, trace, trace_probe;
    vk::UniquePipeline adaptive_trace, adaptive_trace_probe;
    vk::UniquePipeline reflect, reflect_final;
    const char* error{};
    std::uint32_t next_frame{};
    vk::Extent2D last_scene_extent{};
    bool has_history{};
    bool adaptive_trace_failed{};
};

} // namespace Vulkan
#endif
