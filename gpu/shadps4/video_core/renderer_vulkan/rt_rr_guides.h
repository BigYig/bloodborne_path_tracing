// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: DLSS Ray Reconstruction's guide images for path tracing (docs/RT_SHADOWS.md, "DLSS
// Ray Reconstruction"): diffuse albedo, specular albedo, world normals and roughness at the scene
// size, made from the game's G-buffer after the lighting (rt_rr_guides.comp). The upscaler hands
// them to DLSS with the path-traced picture. The reflections' hit distance joins them once the
// frame's reflections are traced (SetSpecularHitDistance).
#pragma once

#include <array>

#include "common/types.h"
#include "video_core/renderer_vulkan/rt_scene_image.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/texture_cache/types.h"

VK_DEFINE_HANDLE(VmaAllocation)

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class RtRrGuides {
public:
    RtRrGuides(const Instance& instance, Scheduler& scheduler,
               VideoCore::TextureCache& texture_cache, Runtime& runtime);
    ~RtRrGuides();

    /// The G-buffer slots it reads (Rasterizer::rt_gbuffer_targets): 0 normal, 1 gloss,
    /// 2 albedo, 3 specular colour.
    struct Inputs {
        VideoCore::ImageId depth, normal, gloss, albedo, specular;
    };
    /// Outside rendering, after the lighting: writes the guides for this frame. `sharp_metal`:
    /// the Sharp highlights amount on metal (0 off), as RtBounce::Options::sharp_metal, so the
    /// roughness is the one the surface is shaded with. `wet_gloss`: the gloss from which wet
    /// ground mirrors with a ray of its own (RtTuning::WetGloss), its roughness then
    /// that ray's; 0 when it takes no such ray. False (nothing recorded) when an input is
    /// missing or does not fit.
    bool Record(const Inputs& inputs, const CameraMotion::View& view, float sharp_metal,
                float wet_gloss);
    /// After the game's forward water draws and before RtBounce::ShadeWaterSurface shades
    /// them: rewrites the last Record's normals, roughness and specular albedo where `picture`
    /// holds a water pixel's raw surface (rt_rr_water.comp), so Ray Reconstruction sees water
    /// there and not the floor under it. Nothing when the picture does not fit the guides.
    void PatchWater(VideoCore::ImageId picture, const CameraMotion::View& view);
    /// After Record and the frame's RT reflections: their specular hit distance
    /// (RtBounce::SpecularHitDistance) and the frame's camera join the guides. Left out (false)
    /// when no reflections were traced (a null image), the image is not the guides' size or
    /// there is no camera.
    bool SetSpecularHitDistance(const Dlss::Resource& hit_distance, const CameraMotion& camera);
    /// The guides of the last Record (valid until the next one).
    [[nodiscard]] const Dlss::Guides& Guides() const noexcept {
        return guides;
    }

private:
    struct Image {
        vk::Image image{};
        VmaAllocation allocation{};
        vk::UniqueImageView view;
    };
    bool Reserve(u32 width, u32 height);
    void Release();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    RtSceneImages scene_images; ///< the G-buffer as bound: reduced proxies or native
    vk::UniqueDescriptorSetLayout layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    vk::UniqueDescriptorSetLayout water_layout; ///< PatchWater's (rt_rr_water.comp)
    vk::UniquePipelineLayout water_pipeline_layout;
    vk::UniquePipeline water_pipeline;
    bool water_logged = false; ///< the last `RT RR guides: water` state printed
    std::array<Image, 4> images; ///< diffuse, specular, normals, roughness
    u32 width = 0, height = 0;
    Dlss::Guides guides{};
    bool warned = false;
};

} // namespace Vulkan
