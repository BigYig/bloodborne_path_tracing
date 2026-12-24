// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <memory>
#include <optional>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include "video_core/renderer_vulkan/scene_resolution.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore { class TextureCache; }
namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;

// Host raster targets (proxies) that stand in for the game's scene targets, which are 1920x1080
// or the size the game was patched to (SceneResolution::Guest). The native-size images are
// kept for unmodified guest compute, integer texture loads, copies and CPU readbacks. All
// native access passes Runtime::Transit.
//
// A frame has two phases, each with its own size. The scene phase draws the scene at the
// render size (the upscaler's preset). The output phase starts once the upscaler has
// reconstructed the scene's HDR picture; the game's post-processing and tone mapping then draw
// at the output size. A phase at the guest's size needs no proxies and draws into the native
// images. An image used in both phases at different sizes has one proxy per phase (tier). A
// tier brought up to date takes the other tier's content directly, never through the native
// image.
class SceneTargets {
public:
    SceneTargets(const Instance&, Scheduler&, Runtime&, VideoCore::TextureCache&);
    using Lookup = std::function<VideoCore::Image*(VideoCore::ImageId, u64)>;
    SceneTargets(const Instance&, Scheduler&, Runtime&, Lookup);
    ~SceneTargets();
    /// Starts a frame in the scene phase with its render and output sizes. Returns true when
    /// a size changed, which releases every proxy.
    bool BeginFrame(SceneResolution::Size scene, SceneResolution::Size output);
    /// The scene's picture is reconstructed; the rest of the frame draws at the output size.
    void BeginOutput() { output_phase = true; }
    /// The current phase's size.
    SceneResolution::Size Size() const { return sizes[output_phase]; }
    /// Whether the current phase draws into proxies (its size is not the guest's).
    bool Reduced() const { return Size() != SceneResolution::Guest(); }
    /// Whether either phase draws into proxies, so a sampled image may have a current proxy.
    bool Proxied() const {
        return sizes[0] != SceneResolution::Guest() || sizes[1] != SceneResolution::Guest();
    }
    /// Whether a proxy can stand in for the image. It must be a scene target of the guest's
    /// size or a half-resolution one, scaled by the same factor (toggle SceneHalfRes).
    bool Eligible(const VideoCore::Image&) const;
    /// Eligible and of the guest's full scene size (the upscaler's inputs, the scene's start).
    bool EligibleScene(const VideoCore::Image&) const;
    /// The proxy size of an eligible image: the scene size divided like the native size.
    SceneResolution::Size ProxySize(const VideoCore::Image&, u32 level = 0) const;
    struct Target {
        vk::Image image;
        vk::ImageView view;
        vk::ImageLayout layout;
        vk::ImageUsageFlags usage;
    };
    Target Attachment(VideoCore::ImageId, const VideoCore::ImageViewInfo&);
    Target Read(VideoCore::ImageId, const VideoCore::ImageViewInfo&,
                vk::PipelineStageFlags2 = vk::PipelineStageFlagBits2::eComputeShader,
                vk::AccessFlags2 = vk::AccessFlagBits2::eShaderRead);
    /// A compute pass's access to the proxy (RtSceneImages). Works like Read; with a write in
    /// `access` the proxy holds the current content afterwards, and the native image resolves
    /// from it when the game reads it natively.
    Target Compute(VideoCore::ImageId, const VideoCore::ImageViewInfo&,
                   vk::PipelineStageFlags2, vk::AccessFlags2);
    void NativeAccess(VideoCore::Image&, vk::AccessFlags2);
    /// The proxy of `image` for sampling when it holds the current content (else nullopt: the
    /// native image is current). Transitions only after other use (attachment, copy).
    /// Mipmapped targets have one proxy per level: views of one level only.
    std::optional<Target> SampleProxy(const VideoCore::Image& image,
                                      const VideoCore::ImageViewInfo& info);
    /// Whether SampleProxy would return the proxy of `image` for these levels.
    [[nodiscard]] bool ProxyCurrent(const VideoCore::Image& image, u32 level = 0,
                                    u32 levels = 1) const;
    /// ProxyCurrent, and `view` (from an earlier SampleProxy) is a view of that proxy. The
    /// other phase's proxy may have become the current one since.
    [[nodiscard]] bool ProxyCurrent(const VideoCore::Image& image, u32 level, u32 levels,
                                    vk::ImageView view) const;
    /// Whether a proxy of `image` holds its current content, i.e. was filled or written since
    /// the last native write (the upscaler's reconstruction, a guest compute pass). A pass
    /// that would bind a stale proxy binds the native image instead (RtSceneImages). Get
    /// would fill the proxy from the native image at the proxy's size, and the pass's write
    /// would then resolve back over the native image's detail.
    [[nodiscard]] bool Current(const VideoCore::Image& image, u32 level = 0) const;
    /// SampleProxy for a view obtained before (valid while Generation() is unchanged): the
    /// layout to sample it in.
    vk::ImageLayout PrepareSample(const VideoCore::Image& image, u32 level = 0);
    /// Changes when proxies and their views are destroyed (BeginFrame with new sizes).
    [[nodiscard]] u64 Generation() const noexcept {
        return generation;
    }
    /// Whether NativeAccess has work for this image (a reduced-size proxy exists).
    [[nodiscard]] bool Tracks(u64 image_uid) const {
        return !copying && tracked.contains(image_uid);
    }
    void ResolveAll();
    bool debug = false; ///< BB_SCENE_DEBUG frame: print resolves and fills
private:
    struct Entry {
        VideoCore::ImageId source{};
        u64 uid = 0;
        u32 level = 0; ///< mip level of the native image this proxy stands for
        u32 tier = 0;  ///< the phase it belongs to (Tier)
        VideoCore::UniqueImage image;
        std::vector<std::pair<VideoCore::ImageViewInfo, vk::UniqueImageView>> views;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        SceneResolution::Coherence state;
    };
    /// One proxy of an image per phase. Phases of the same size share the scene tier.
    enum Tier : u32 { SceneTier, OutputTier, TierCount };
    static constexpr u64 Key(u64 uid, u32 level, u32 tier) {
        return uid << 5 | u64(tier) << 4 | level;
    }
    [[nodiscard]] u32 ActiveTier() const {
        return output_phase && sizes[OutputTier] != sizes[SceneTier] ? OutputTier : SceneTier;
    }
    [[nodiscard]] Entry* Find(u64 uid, u32 level, u32 tier) const;
    /// The proxy of `image` that holds its current content, the current phase's when both do.
    [[nodiscard]] Entry* CurrentEntry(const VideoCore::Image& image, u32 level) const;
    /// The current phase's proxy, brought up to date (Fill).
    Entry& Get(VideoCore::ImageId, u32 level = 0);
    /// Brings a proxy up to date from the other tier's proxy when that holds the current
    /// content, else from the native image.
    void Fill(Entry&, VideoCore::Image&);
    void CopyTier(Entry& from, Entry& to, VideoCore::Image&);
    /// Marks a write to this proxy; it alone holds the current content.
    void Written(Entry&);
    vk::ImageView View(Entry&, const VideoCore::Image&, const VideoCore::ImageViewInfo&);
    void Copy(Entry&, VideoCore::Image&, bool to_native);
    // Depth/stencil formats without blit support (D32S8 on RADV) are resampled by a
    // fullscreen draw writing gl_FragDepth and, with stencil export, the stencil value.
    vk::FormatFeatureFlags Features(vk::Format) const;
    bool Blittable(vk::Format) const;
    bool ShaderResampled(const VideoCore::Image&) const;
    void Resample(vk::Image src, vk::Image dst, const VideoCore::Image& original,
                  vk::Extent2D dst_size);
    vk::Pipeline ResamplePipeline(vk::Format, bool stencil);
    void CreateResampleResources();
    void Transition(Entry&, vk::ImageAspectFlags, vk::ImageLayout,
                    vk::PipelineStageFlags2, vk::AccessFlags2);
    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    Lookup lookup;
    /// bbport: frees unused textures, up to the bytes given (TextureCache::ReclaimMemory).
    std::function<u64(u64)> reclaim;
    /// Size of each phase.
    std::array<SceneResolution::Size, TierCount> sizes{SceneResolution::Guest(),
                                                        SceneResolution::Guest()};
    bool output_phase = false;
    std::unordered_map<u64, std::unique_ptr<Entry>> entries; ///< by Key(uid, level, tier)
    std::unordered_set<u64> tracked; ///< uids with proxies
    bool copying = false;
    bool force_stencil_bits = false; ///< test the portable resampler on any driver
    u64 generation = 0;
    mutable std::unordered_map<vk::Format, vk::FormatFeatureFlags> format_features;
    mutable std::array<vk::FormatFeatureFlags, 256> format_table{};
    mutable std::array<bool, 256> format_known{};
    std::array<std::pair<u64, Entry*>, 8> recent{}; ///< last entries by Key
    u32 recent_next = 0;
    vk::UniqueShaderModule fs_tri_vert, depth_frag, depth_stencil_frag, stencil_bits_frag;
    vk::UniqueDescriptorSetLayout resample_set_layout;
    vk::UniquePipelineLayout resample_layout;
    std::vector<std::pair<std::pair<vk::Format, bool>, vk::UniquePipeline>> resample_pipelines;
};
} // namespace Vulkan
