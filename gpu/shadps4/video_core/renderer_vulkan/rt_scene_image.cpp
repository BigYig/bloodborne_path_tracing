// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_scene_image.h"

#include <algorithm>
#include <cstdio>
#include "bbport_pt_log.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

RtSceneImages::RtSceneImages(const Instance& instance_, Scheduler& scheduler_,
                             VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_} {}

RtSceneImages::Described RtSceneImages::Describe(VideoCore::ImageId id) {
    auto& image = texture_cache.GetImage(id);
    Described described{.image = &image,
                        .width = image.info.size.width,
                        .height = image.info.size.height};
    // The current phase's proxy while a proxy holds the current content (SceneTargets: the
    // render size before the upscale, the output size after it); the native image after a
    // native write, and after the upscale at an output of the guest's size, whose draws are
    // native. A stale proxy would be filled from the native at the reduced size, and the
    // pass's write resolved back over the native's detail with a nearest blit, pixelating the
    // reconstructed picture.
    if (SceneTargets* targets = runtime.scene_targets;
        targets && targets->Reduced() && targets->Eligible(image) && targets->Current(image)) {
        const auto size = targets->ProxySize(image);
        described.width = size.width;
        described.height = size.height;
        described.proxy = true;
    }
    return described;
}

RtSceneImage RtSceneImages::Bind(VideoCore::ImageId id, vk::Format format,
                                 vk::ImageAspectFlags aspect,
                                 std::optional<vk::ImageUsageFlags> usage,
                                 vk::AccessFlags2 access, vk::PipelineStageFlags2 stages) {
    const Described described = Describe(id);
    RtSceneImage bound{.native = described.image,
                       .width = described.width,
                       .height = described.height,
                       .proxy = described.proxy};
    // Render and output sizes alternate every frame. Both bindings stay known until
    // the scene targets are actually recreated.
    if (BbPtLog::Detailed()) {
        const u64 generation = runtime.scene_targets ? runtime.scene_targets->Generation() : 0;
        if (generation != logged_generation) {
            logged_generation = generation;
            logged.clear();
        }
        const Logged kind{bound.proxy, bound.width, bound.height};
        if (std::find(logged.begin(), logged.end(), kind) == logged.end()) {
            logged.push_back(kind);
            std::printf("RT scene: a pass binds %s (%ux%u)\n",
                        bound.proxy ? "the live path's scene targets"
                                    : "the game's native scene targets",
                        bound.width, bound.height);
        }
    }
    if (bound.proxy) {
        const bool storage = usage && (*usage & vk::ImageUsageFlagBits::eStorage);
        VideoCore::ImageViewInfo info{};
        info.format = format;
        info.is_storage = storage;
        const auto target = runtime.scene_targets->Compute(id, info, stages, access);
        bound.image = target.image;
        bound.view = target.view;
        return bound;
    }
    const vk::ImageViewUsageCreateInfo usage_info{.usage = usage.value_or(vk::ImageUsageFlags{})};
    bound.image = vk::Image(described.image->backing->image);
    bound.view = Check(instance.GetDevice().createImageView({
        .pNext = usage ? &usage_info : nullptr,
        .image = bound.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    }));
    runtime.Transit(described.image, vk::ImageLayout::eGeneral, stages, access);
    return bound;
}

void RtSceneImages::Release(const RtSceneImage& image) {
    if (!image || image.proxy) {
        return;
    }
    scheduler.DeferOperation(
        [device = instance.GetDevice(), view = image.view] { device.destroyImageView(view); });
}

} // namespace Vulkan
