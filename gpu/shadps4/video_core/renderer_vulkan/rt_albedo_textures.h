// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the albedo textures of the cached RT scene (docs/RT_SHADOWS.md, "Textures at ray
// hits"): one 256x256 RGBA8 layer with Levels mip levels per game texture in an RT-owned array,
// copied once when a cached entry first needs it. Stored sRGB-encoded and sampled through an sRGB
// view, as the game's own textures are (BC1 sRGB). RT passes read the albedo of off-screen hits
// from it.

#pragma once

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
namespace Core {
class MemoryManager;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class RtAlbedoTextures {
public:
    /// Hunter's Dream uses under 200 distinct albedo textures. 341 KiB a layer with its levels.
    static constexpr u32 Size = 256, Levels = 5, Layers = 256;

    RtAlbedoTextures(const Instance& instance, Scheduler& scheduler,
                     VideoCore::TextureCache& texture_cache, Runtime& runtime,
                     Core::MemoryManager& memory);
    ~RtAlbedoTextures();

    [[nodiscard]] bool Enabled() const noexcept { return bool(view); }
    /// The array has been written once (its layout is general): RT passes may sample it.
    [[nodiscard]] bool Ready() const noexcept { return initialized; }

    /// The layer holding `sharp` (sampled as `resource`); a new one is copied at the next Flush.
    /// A texture with the same contents as one already held shares its layer: the game reloads
    /// map pieces and their textures at other addresses. Nothing when the array is full.
    std::optional<u32> Request(const AmdGpu::Image& sharp, const Shader::ImageResource& resource);

    /// Frame start (outside rendering): records the copies requested since the last call.
    /// A new cache generation (area change) frees every layer first.
    void Flush(u64 generation);

    [[nodiscard]] vk::ImageView View() const noexcept { return *view; }
    [[nodiscard]] vk::Sampler Sampler() const noexcept { return *sampler; }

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
    Core::MemoryManager& memory;

    vk::Image image{};
    VmaAllocation allocation{};
    u64 bytes = 0;
    vk::UniqueImageView view;                          ///< all of it, sRGB, sampled
    std::vector<vk::UniqueImageView> storage_views;    ///< per level, UNORM, written
    vk::UniqueSampler sampler;         ///< linear, repeat, all levels: for the RT passes
    vk::UniqueSampler source_sampler;  ///< linear, repeat, all levels: for the copy
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    bool initialized = false; ///< the array has left the undefined layout

    std::unordered_map<u64, u32> layers;   ///< sharp hash -> layer (NoLayer: none was free)
    static constexpr u32 NoLayer = ~0u;
    std::unordered_map<u64, u32> contents; ///< ContentKey -> layer
    /// The sharp without its address and a hash of its data (samples of its first ContentBytes).
    u64 ContentKey(const AmdGpu::Image& sharp, const Shader::ImageResource& resource) const;
    static constexpr u64 ContentBytes = 1ull << 20;
    u64 shared = 0; ///< report: sharps that reused another's layer
    std::vector<Pending> pending;
    u64 generation = 0;
    u32 copied = 0, failed = 0;
    bool full_logged = false;
};

} // namespace Vulkan
