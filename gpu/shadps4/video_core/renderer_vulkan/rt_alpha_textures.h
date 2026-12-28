// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: alpha of the textures that alpha-tested RT casters use (docs/RT_SHADOWS.md,
// "Foliage"): one 256x256 R8 layer per texture in an RT-owned array, copied once when a cached
// entry first needs it. Shadow rays sample it to reproduce the pixel shader's alpha test.

#pragma once

#include <bitset>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"

VK_DEFINE_HANDLE(VmaAllocation)

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class RtAlphaTextures {
public:
    static constexpr u32 Size = 256, Layers = 512;

    RtAlphaTextures(const Instance& instance, Scheduler& scheduler,
                    VideoCore::TextureCache& texture_cache, Runtime& runtime);
    ~RtAlphaTextures();

    [[nodiscard]] bool Enabled() const noexcept { return bool(view); }
    /// The array has been written once (its layout is general): shadow rays may sample it.
    [[nodiscard]] bool Ready() const noexcept { return initialized; }

    /// The layer holding the alpha of `sharp` (sampled as `resource`); a new one is copied at
    /// the next Flush. Nothing when the array is full.
    std::optional<u32> Request(const AmdGpu::Image& sharp, const Shader::ImageResource& resource);

    /// Frame start (outside rendering): records the copies requested since the last call.
    /// A new cache generation (area change) frees every layer first.
    void Flush(u64 generation);

    [[nodiscard]] vk::ImageView View() const noexcept { return *view; }
    [[nodiscard]] vk::Sampler Sampler() const noexcept { return *sampler; }
#ifndef BB_PT_PUBLIC
    // A layer is safe to bake only after its copy was recorded for the current cache.
    const std::bitset<Layers>* CopiedLayers(u64 current) const {
        return generation == current ? &copied_layers : nullptr;
    }
#endif

private:
    struct Pending {
        AmdGpu::Image sharp;
        Shader::ImageResource resource;
        u32 layer;
    };
    void Copy(const Pending& pending);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;

    vk::Image image{};
    VmaAllocation allocation{};
    vk::UniqueImageView view;          ///< the whole array, sampled by shadow rays
    vk::UniqueImageView storage_view;  ///< the whole array, written by the copy
    vk::UniqueSampler sampler;         ///< linear, repeat: for the shadow rays
    vk::UniqueSampler source_sampler;  ///< linear, repeat, all levels: for the copy
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    bool initialized = false; ///< the array has left the undefined layout

    std::unordered_map<u64, u32> layers; ///< sharp hash -> layer
    std::vector<Pending> pending;
    u64 generation = 0;
#ifndef BB_PT_PUBLIC
    std::bitset<Layers> copied_layers;
#endif
    u32 copied = 0, failed = 0;
    bool full_logged = false;
};

} // namespace Vulkan
