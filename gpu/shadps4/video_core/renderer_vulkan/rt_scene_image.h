// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/scene_resolution.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
struct Image;
} // namespace VideoCore

namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;

/// A game scene target as an RT pass binds it (docs/RT_SHADOWS.md, "RT at the scene's size").
/// With the live resolution path drawing the scene into reduced proxies (SceneTargets: an
/// upscaler preset below Native AA), the proxy while it holds the current content
/// (SceneTargets::Current); else the game's native image. After the upscaler reconstructed
/// the scene colour natively, a pass works on the reconstruction, never a copy. Every RT pass
/// takes its size from the images it binds, so the trace, the fog grid and the Ray
/// Reconstruction guides follow the preset, and Ray Reconstruction reconstructs the picture
/// they lit at that size.
struct RtSceneImage {
    VideoCore::Image* native = nullptr; ///< the game's image (its format and usage flags)
    vk::Image image{};                  ///< the image bound: the proxy or the native image
    vk::ImageView view{};               ///< a view of `image`: made here, or the proxy's
    u32 width = 0, height = 0;          ///< the bound image's size
    bool proxy = false;                 ///< `view` belongs to SceneTargets: never destroyed here
    explicit operator bool() const noexcept {
        return bool(view);
    }
};

class RtSceneImages {
public:
    RtSceneImages(const Instance& instance, Scheduler& scheduler,
                  VideoCore::TextureCache& texture_cache, Runtime& runtime);

    /// How a pass would bind `id` now: the game's image, and the size it is bound at (the
    /// proxy's while the scene is reduced, the image is a scene target and its proxy holds the
    /// current content). No side effects: for a pass's fits checks before it binds.
    struct Described {
        VideoCore::Image* image = nullptr;
        u32 width = 0, height = 0;
        bool proxy = false;
    };
    Described Describe(VideoCore::ImageId id);

    /// Binds `id` for a compute pass, outside rendering: the proxy transitioned to General
    /// (and, with a write in `access`, marked written so the game's native reads resolve it),
    /// or the native image through Runtime::Transit (the caller's FlushBarriers records it)
    /// with a view made here. `usage` restricts a made view (vk::ImageViewUsageCreateInfo);
    /// none keeps the image's.
    RtSceneImage Bind(VideoCore::ImageId id, vk::Format format, vk::ImageAspectFlags aspect,
                      std::optional<vk::ImageUsageFlags> usage, vk::AccessFlags2 access,
                      vk::PipelineStageFlags2 stages = vk::PipelineStageFlagBits2::eComputeShader);

    /// Destroys a made view once the GPU is done with the frame (nothing for a proxy's).
    void Release(const RtSceneImage& image);

private:
    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    /// The kinds of bind logged at the current scene size (a line each when first seen).
    struct Logged {
        bool proxy;
        u32 width, height;
        bool operator==(const Logged&) const = default;
    };
    std::vector<Logged> logged;
    u64 logged_generation = 0;
};

} // namespace Vulkan
