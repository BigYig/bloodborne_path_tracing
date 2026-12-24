// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: RT debug view (docs/RT_SHADOWS.md), drawn over the finished frame:
// - geometry (M1a step 5): traces the scene depth's surface points against the TLAS and colours
//   the frame by the distance error.
#pragma once

#include <array>
#include <memory>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class RtGeometryCache;
struct RtBuffer;

class RtDebugView {
public:
    RtDebugView(const Instance& instance, Scheduler& scheduler,
                VideoCore::TextureCache& texture_cache, Runtime& runtime,
                const RtGeometryCache& cache);
    ~RtDebugView();

    /// At the display pass, before CameraMotion::OnDisplayPass: draws over `frame`.
    /// `probe`: the probed point (0-1 of the frame; negative: the centre).
    void Record(VideoCore::ImageId frame, VideoCore::ImageId depth, const CameraMotion::View& view,
                std::array<u32, 2> render_size, vk::AccelerationStructureKHR tlas,
                std::array<float, 2> probe = {-1.0f, -1.0f});

private:
    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    bool warned = false;
    u32 skipped_reasons = 0;   ///< Record's early exits already logged (bits)
    bool drawn_logged = false; ///< the first drawn view logged
    void ReportProbe();
    const RtGeometryCache& cache;
    std::unique_ptr<RtBuffer> probe; ///< centre pixel hit (host visible)
    u64 probe_tick = 0;
    u64 report_tick = 0; ///< a recorded probe to print once the GPU is done with it (0: none)
    u64 records = 0;
};

} // namespace Vulkan
