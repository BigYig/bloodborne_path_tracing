// SPDX-License-Identifier: GPL-2.0-or-later
// Run the production exposure shader against synthetic HDR scenes and read its output and state.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>

#ifndef BB_PT_PUBLIC
#include "bbport_post.h"
#endif
#include "video_core/host_shaders/rt_exposure_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"

namespace {

struct Params {
    s32 mode = 0;
    float glare = 0, levels = 1, expose = 1;
    std::array<s32, 4> control{1, 1, 0, 0}; // meter, reset, grade flags, local
    std::array<float, 4> limits{0.03f, 0.25f, 16.0f, 0.0f};
    std::array<float, 4> response{0.25f, 0.5f, 0.0f, 0.5f};
    std::array<float, 4> scene_info{};
    std::array<float, 4> local_options{1.0f, 0.0f, -1.0f, -1.0f};
#ifndef BB_PT_PUBLIC
    std::array<float, 4> grade{};
    std::array<float, 4> tint{};
#endif
};
#ifdef BB_PT_PUBLIC
static_assert(sizeof(Params) == 96);
#else
static_assert(sizeof(Params) == 128);
#endif

// Test inputs use nonnegative normal binary16 values and zero.
u16 Half(float value) {
    if (value == 0.0f) {
        return 0;
    }
    int exponent;
    const float mantissa = std::frexp(value, &exponent);
    return u16((exponent + 13) * 1024 + std::lround(mantissa * 2048.0f));
}

float Float(u16 value) {
    const int exponent = (value >> 10) & 31;
    const float mantissa = float(value & 1023);
    const float magnitude = exponent == 0 ? std::ldexp(mantissa, -24)
                                          : std::ldexp(1.0f + mantissa / 1024.0f, exponent - 15);
    return value & 0x8000 ? -magnitude : magnitude;
}

bool CheckVk(const char* operation, vk::Result result) {
    if (result == vk::Result::eSuccess) {
        return true;
    }
    std::fprintf(stderr, "RT exposure shader: %s failed (%d)\n", operation, int(result));
    return false;
}

} // namespace

int main() {
    using namespace Vulkan;
    std::fputs("RT exposure shader: initializing Vulkan\n", stderr);
    Instance instance(0, false);
    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    const auto get_instance_proc = loader.getProcAddress<PFN_vkGetInstanceProcAddr>(
        "vkGetInstanceProcAddr");
    if (!get_instance_proc) {
        std::fputs("RT exposure shader: Vulkan loader entry point unavailable\n", stderr);
        return 1;
    }
    d.init(get_instance_proc);
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());
    const auto device = instance.GetDevice();
    Scheduler scheduler(instance);

    constexpr u32 size = 128, scene_size = 96, tiles = (size + 31) / 32;
    constexpr u32 boundary = 56;
    using ScenePixel = std::array<u32, 2>;
    constexpr auto format = vk::Format::eR16G16B16A16Sfloat;
    constexpr auto general = vk::ImageLayout::eGeneral;
    constexpr auto compute = vk::ShaderStageFlagBits::eCompute;
    constexpr vk::ImageSubresourceRange color{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const auto create_image = [&](VideoCore::UniqueImage& image, u32 extent) {
        return image.TryCreate({.imageType = vk::ImageType::e2D, .format = format,
                      .extent = {extent, extent, 1}, .mipLevels = 1, .arrayLayers = 1,
                      .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
                      .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                               vk::ImageUsageFlagBits::eTransferSrc |
                               vk::ImageUsageFlagBits::eTransferDst});
    };
    VideoCore::UniqueImage picture(device, instance.GetAllocator());
    VideoCore::UniqueImage level(device, instance.GetAllocator());
    if (!create_image(picture, size) || !create_image(level, size / 4)) {
        std::fputs("RT exposure shader: image allocation failed\n", stderr);
        return 1;
    }
    const auto create_view = [&](vk::Image image) {
        return device.createImageViewUnique(
            {.image = image, .viewType = vk::ImageViewType::e2D, .format = format,
             .subresourceRange = color}, nullptr, d);
    };
    auto [picture_result, picture_view] = create_view(vk::Image(picture));
    auto [level_result, level_view] = create_view(vk::Image(level));
    auto [sampler_result, sampler] = device.createSamplerUnique({}, nullptr, d);
    if (!CheckVk("create HDR image view", picture_result) ||
        !CheckVk("create glare image view", level_result) ||
        !CheckVk("create sampler", sampler_result)) {
        return 1;
    }

    using Pixel = std::array<u16, 4>;
    auto upload = RtBuffer::Create(instance, size * size * sizeof(Pixel),
                                   vk::BufferUsageFlagBits::eTransferSrc, RtBuffer::Memory::Upload);
    auto output = RtBuffer::Create(instance, sizeof(Pixel), vk::BufferUsageFlagBits::eTransferDst,
                                   RtBuffer::Memory::Readback);
    using Eye = std::array<float, 8>;
    auto eye = RtBuffer::Create(instance, sizeof(Eye), {}, RtBuffer::Memory::Readback);
    auto histogram = RtBuffer::Create(instance, 256 * sizeof(u32),
                                      vk::BufferUsageFlagBits::eTransferDst,
                                      RtBuffer::Memory::Device);
    auto scene = RtBuffer::Create(instance, scene_size * scene_size * sizeof(ScenePixel), {},
                                  RtBuffer::Memory::Upload);
    auto scratch = RtBuffer::Create(instance, tiles * tiles * 32 * 2 * sizeof(float), {},
                                    RtBuffer::Memory::Device);
    using Probe = std::array<float, 4>;
    auto probe = RtBuffer::Create(instance, sizeof(Probe), {}, RtBuffer::Memory::Readback);
    if (!upload || !output || !eye || !histogram || !scene || !scratch || !probe) {
        std::fputs("RT exposure shader: buffer allocation failed\n", stderr);
        return 1;
    }

    using Descriptor = vk::DescriptorType;
    const std::array<vk::DescriptorSetLayoutBinding, 8> bindings{{
        {0, Descriptor::eCombinedImageSampler, 1, compute},
        {1, Descriptor::eStorageImage, 1, compute},
        {12, Descriptor::eStorageBuffer, 1, compute},
        {13, Descriptor::eStorageImage, 1, compute},
        {14, Descriptor::eStorageBuffer, 1, compute},
        {15, Descriptor::eStorageBuffer, 1, compute},
        {16, Descriptor::eStorageBuffer, 1, compute},
        {17, Descriptor::eStorageBuffer, 1, compute},
    }};
    auto [descriptors_result, descriptors] = device.createDescriptorSetLayoutUnique(
        {.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
         .bindingCount = u32(bindings.size()), .pBindings = bindings.data()}, nullptr, d);
    if (!CheckVk("create descriptor layout", descriptors_result)) {
        return 1;
    }
    const vk::PushConstantRange push{compute, 0, sizeof(Params)};
    auto [layout_result, layout] = device.createPipelineLayoutUnique(
        {.setLayoutCount = 1, .pSetLayouts = &*descriptors,
         .pushConstantRangeCount = 1, .pPushConstantRanges = &push}, nullptr, d);
    auto [module_result, module] = device.createShaderModuleUnique(
        {.codeSize = sizeof(RT_EXPOSURE_COMP), .pCode = RT_EXPOSURE_COMP}, nullptr, d);
    if (!CheckVk("create pipeline layout", layout_result) ||
        !CheckVk("create shader module", module_result)) {
        return 1;
    }
    auto [pipeline_result, pipeline] = device.createComputePipelineUnique(
        {}, {.stage = {.stage = compute, .module = *module, .pName = "main"},
             .layout = *layout}, nullptr, d);
    if (!CheckVk("create exposure pipeline", pipeline_result)) {
        return 1;
    }
    std::fputs("RT exposure shader: setup complete\n", stderr);

    const vk::DescriptorImageInfo sampled{*sampler, *level_view, general};
    const vk::DescriptorImageInfo quarter{{}, *level_view, general};
    const vk::DescriptorImageInfo hdr{{}, *picture_view, general};
    const vk::DescriptorBufferInfo eye_info{eye->buffer, 0, eye->size};
    const vk::DescriptorBufferInfo histogram_info{histogram->buffer, 0, histogram->size};
    const vk::DescriptorBufferInfo scene_info{scene->buffer, 0, scene->size};
    const vk::DescriptorBufferInfo scratch_info{scratch->buffer, 0, scratch->size};
    const vk::DescriptorBufferInfo probe_info{probe->buffer, 0, probe->size};
    const std::array<vk::WriteDescriptorSet, 8> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = Descriptor::eCombinedImageSampler,
         .pImageInfo = &sampled},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = Descriptor::eStorageImage,
         .pImageInfo = &quarter},
        {.dstBinding = 12, .descriptorCount = 1, .descriptorType = Descriptor::eStorageBuffer,
         .pBufferInfo = &eye_info},
        {.dstBinding = 13, .descriptorCount = 1, .descriptorType = Descriptor::eStorageImage,
         .pImageInfo = &hdr},
        {.dstBinding = 14, .descriptorCount = 1, .descriptorType = Descriptor::eStorageBuffer,
         .pBufferInfo = &histogram_info},
        {.dstBinding = 15, .descriptorCount = 1, .descriptorType = Descriptor::eStorageBuffer,
         .pBufferInfo = &scene_info},
        {.dstBinding = 16, .descriptorCount = 1, .descriptorType = Descriptor::eStorageBuffer,
         .pBufferInfo = &scratch_info},
        {.dstBinding = 17, .descriptorCount = 1, .descriptorType = Descriptor::eStorageBuffer,
         .pBufferInfo = &probe_info},
    }};
    constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
    constexpr auto host = vk::PipelineStageFlagBits2::eHost;
    constexpr auto memory = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
    const auto barrier = [&](vk::CommandBuffer cmd, vk::PipelineStageFlags2 source,
                             vk::AccessFlags2 source_access, vk::PipelineStageFlags2 dest,
                             vk::AccessFlags2 dest_access) {
        const vk::MemoryBarrier2 dependency{
            .srcStageMask = source, .srcAccessMask = source_access,
            .dstStageMask = dest, .dstAccessMask = dest_access};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &dependency}, d);
    };

    bool passed = true;
    const auto check = [&](const char* label, float actual, float expected, float tolerance) {
        if (std::abs(actual - expected) <= tolerance) {
            return;
        }
        passed = false;
        std::fprintf(stderr, "%s: %.6f, expected %.6f (+/-%.6f)\n",
                     label, actual, expected, tolerance);
    };
    struct Result {
        Eye state;
        float red, green, blue;
        Probe diagnostic;
    };
    auto* state = static_cast<Eye*>(eye->mapped);
    *state = {0.1f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    enum class Scene { Uniform, SplitDepth, SameDepth, SkyBright, SkyDark };
    const auto run = [&](float luminance, Params params = {}, u32 bright_tiles = 0,
                         bool read_bright_tile = false, Scene geometry = Scene::Uniform,
                         std::array<float, 3> channels = {1.0f, 1.0f, 1.0f}) {
        params.scene_info = {float(scene_size), float(scene_size), 0.25f, -0.25f};
        const s32 sample_x = geometry == Scene::Uniform ? (read_bright_tile ? 1 : size - 1)
                                                        : (read_bright_tile ? 1 : boundary + 4);
        const s32 sample_y = geometry == Scene::Uniform ? sample_x : size / 2;
        if (params.control[3] != 0) {
            params.local_options[2] = float(sample_x);
            params.local_options[3] = float(sample_y);
        }
        auto& diagnostic = *static_cast<Probe*>(probe->mapped);
        diagnostic.fill(-1.0f);
        auto* scene_pixels = static_cast<ScenePixel*>(scene->mapped);
        for (u32 y = 0; y < scene_size; ++y) {
            for (u32 x = 0; x < scene_size; ++x) {
                const bool bright_side = x < boundary * scene_size / size;
                float distance = 2.0f;
                if (bright_side && (geometry == Scene::SplitDepth || geometry == Scene::SkyDark)) {
                    distance = 12.0f;
                }
                if ((bright_side && geometry == Scene::SkyBright) ||
                    (!bright_side && geometry == Scene::SkyDark)) {
                    distance = 0.0f;
                }
                scene_pixels[y * scene_size + x] = {0, u32(Half(distance)) << 16};
            }
        }
        auto* pixels = static_cast<Pixel*>(upload->mapped);
        for (u32 y = 0; y < size; ++y) {
            for (u32 x = 0; x < size; ++x) {
                const u32 tile = (y / 4) * (size / 4) + x / 4;
                const float input = geometry != Scene::Uniform && x < boundary ? 0.03f
                                    : tile < bright_tiles ? 4.0f : luminance;
                pixels[y * size + x] = {Half(input * channels[0]), Half(input * channels[1]),
                                        Half(input * channels[2]), Half(0.375f)};
            }
        }
        const auto cmd = scheduler.CommandBuffer();
        std::array<vk::ImageMemoryBarrier2, 2> transitions{};
        const std::array images{vk::Image(picture), vk::Image(level)};
        for (u32 i = 0; i < images.size(); ++i) {
            transitions[i] = {.srcStageMask = all, .dstStageMask = all, .dstAccessMask = memory,
                              .oldLayout = vk::ImageLayout::eUndefined, .newLayout = general,
                              .image = images[i], .subresourceRange = color};
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(transitions.size()),
                              .pImageMemoryBarriers = transitions.data()}, d);
        const vk::BufferImageCopy input_copy{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {size, size, 1}};
        cmd.copyBufferToImage(upload->buffer, images[0], general, input_copy, d);
        cmd.fillBuffer(histogram->buffer, 0, histogram->size, 0, d);
        barrier(cmd, all, memory, all, memory);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline, d);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes, d);
        const auto dispatch = [&](s32 mode, u32 groups) {
            params.mode = mode;
            cmd.pushConstants(*layout, compute, 0, sizeof(params), &params, d);
            cmd.dispatch(groups, groups, 1, d);
            barrier(cmd, all, memory, all, memory);
        };
        // As in ApplyExposure, a grade alone must work without a meter or glare pyramid.
        if (params.control[0] != 0 || params.glare > 0.0f) {
            dispatch(0, size / 32);
        }
        if (params.control[0] != 0) {
            dispatch(4, 1);
        }
        if (params.control[0] != 0 && params.control[3] != 0) {
            dispatch(5, tiles);
        }
        dispatch(3, size / 8);
        const vk::BufferImageCopy result_copy{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {sample_x, sample_y, 0}, .imageExtent = {1, 1, 1}};
        cmd.copyImageToBuffer(images[0], general, output->buffer, result_copy, d);
        barrier(cmd, all, memory, host, vk::AccessFlagBits2::eHostRead);
        scheduler.Finish();
        const auto pixel = *static_cast<const Pixel*>(output->mapped);
        check("alpha", Float(pixel[3]), 0.375f, 0.0f);
        check("exposure preserves the cache fade measurement", (*state)[0], 0.1f, 0.0f);
        return Result{*state, Float(pixel[0]), Float(pixel[1]), Float(pixel[2]), diagnostic};
    };

    const auto key = run(0.03f);
    check("key gain", key.state[5], 1.0f, 0.035f);
    const auto dark = run(0.0075f);
    check("dark gain", dark.state[5], 2.0f, 0.07f);
    check("automatic output", dark.red, 0.0075f * dark.state[5], 0.00004f);
    const auto spark = run(0.0075f, {}, 1);
    check("isolated spark rejection", spark.state[5], dark.state[5], 0.025f);
    const auto opening = run(0.0075f, {}, 32);
    check("bright opening protection", opening.state[5], 0.5f * dark.state[5], 0.04f);

    Params track;
    track.control[1] = 0;
    const auto fading = run(0.0f, track);
    check("fade holds exposure", fading.state[5], opening.state[5], 0.0f);
    const auto easing = run(0.0075f, track);
    check("dark easing in stops", easing.state[5],
          opening.state[5] * std::pow(easing.state[6] / opening.state[5], track.response[0]),
          0.0001f);
    const auto daylight = run(16.0f, track);
    check("minimum gain", daylight.state[6], 0.25f, 0.0f);
    check("daylight brake and easing", daylight.state[5], 0.25f * std::sqrt(2.0f), 0.0001f);

    Params recovery;
    const auto plain_shadow = run(0.0075f, recovery, 1);
    recovery.response[2] = 1.0f;
    const auto recovered_shadow = run(0.0075f, recovery, 1);
    if (!(recovered_shadow.red > plain_shadow.red + 0.001f)) {
        std::fprintf(stderr, "shadow recovery did not lift the dark output: %.6f -> %.6f\n",
                     plain_shadow.red, recovered_shadow.red);
        passed = false;
    }
    check("shadow recovery preserves highlights", run(0.0075f, recovery, 1, true).red,
          run(0.0075f, {}, 1, true).red, 0.0f);

    Params limits;
    limits.limits[3] = 1.0f;
    check("positive compensation doubles gain", run(0.0075f, limits).state[5],
          2.0f * dark.state[5], 0.0001f);
    limits.limits[3] = -1.0f;
    check("negative compensation halves gain", run(0.0075f, limits).state[5],
          0.5f * dark.state[5], 0.0001f);
    limits.limits = {0.03f, 0.75f, 1.25f, 3.0f};
    check("maximum gain", run(0.0075f, limits).state[5], 1.25f, 0.0001f);
    run(0.0075f);
    limits.control[1] = 0;
    check("live maximum narrows held gain during black", run(0.0f, limits).state[5],
          1.25f, 0.0001f);
    limits.limits[3] = -3.0f;
    check("raised minimum limits target", run(16.0f, limits).state[6], 0.75f, 0.0001f);

    Params expired;
    expired.expose = 0.0f;
    expired.control[0] = 0;
    const auto stale = run(0.0075f, expired);
    check("expired gain is not applied", stale.red, Float(Half(0.0075f)), 0.0f);
    Params glare;
    glare.control[0] = 0;
    glare.expose = 0.0f;
    glare.glare = 0.5f;
    glare.levels = 2.0f;
    check("single-level glare mix", run(0.125f, glare).red, 0.09375f, 0.0f);

    constexpr float foreground = 0.0005f;
    Params local;
    local.control[3] = 1;
    const auto global_split = run(foreground, {}, 0, false, Scene::SplitDepth);
    const auto local_split = run(foreground, local, 0, false, Scene::SplitDepth);
    const auto local_flat = run(foreground, local, 0, false, Scene::SameDepth);
    for (u32 i = 4; i < global_split.state.size(); ++i) {
        check("local exposure leaves global meter unchanged", local_split.state[i],
              global_split.state[i], 0.0f);
    }
    if (!(local_split.red > global_split.red + 0.00005f &&
          local_split.red > local_flat.red + 0.00005f)) {
        std::fprintf(stderr, "local exposure depth boundary: global %g, split %g, same %g\n",
                     global_split.red, local_split.red, local_flat.red);
        passed = false;
    }
    const auto local_bright = run(foreground, local, 0, true, Scene::SplitDepth);
    const auto global_bright = run(foreground, {}, 0, true, Scene::SplitDepth);
    check("local exposure preserves the bright surface", local_bright.red, global_bright.red, 0.0f);
    check("local exposure preserves sky",
          run(foreground, local, 0, false, Scene::SkyDark).red, global_split.red, 0.0f);
    check("sky brightness does not enter the depth-filtered estimate",
          run(foreground, local, 0, false, Scene::SkyBright).red, local_split.red, 0.00006f);
    check("uniform scene has no local lift", run(0.0075f, local).red, dark.red, 0.0f);
    local.limits[2] = global_split.state[5] * 1.1f;
    const auto capped = run(foreground, local, 0, false, Scene::SplitDepth);
    check("local lift stops at the global gain limit", capped.red,
          Float(Half(foreground)) * local.limits[2], 0.000003f);
    local.limits[2] = 16.0f;
    local.local_options[0] = 0.0f;
    check("zero local strength matches global output",
          run(foreground, local, 0, false, Scene::SplitDepth).red, global_split.red, 0.0f);
    local.local_options[0] = 2.0f;
    const auto stronger = run(foreground, local, 0, false, Scene::SplitDepth);
    const float peak_ratio = global_split.red / local.limits[0];
    const float highlight_at = std::clamp((std::log2(peak_ratio) + 3.25f) / 4.25f, 0.0f, 1.0f);
    const float highlight_ceiling =
        2.5f * (1.0f - highlight_at * highlight_at * (3.0f - 2.0f * highlight_at));
    const float baseline_stops = std::clamp((local_split.diagnostic[2] - 0.5f) / 3.0f,
                                           0.0f, 1.5f);
    check("strength one follows the baseline response", local_split.diagnostic[1],
          std::exp2(baseline_stops), 0.002f);
    const float headroom_stops = std::log2(local.limits[2] / stronger.state[5]);
    const float requested = std::clamp((stronger.diagnostic[2] - 0.5f) * (2.0f / 3.0f),
                                       0.0f, std::min(2.5f, headroom_stops));
    const float expected_stops = std::max(baseline_stops, std::min(requested, highlight_ceiling));
    check("strength two follows the extended and capped response", stronger.diagnostic[1],
          std::exp2(expected_stops), 0.01f);
    check("diagnostic reports global gain", stronger.diagnostic[0], stronger.state[5], 0.0001f);
    check("diagnostic multiplier matches output", stronger.red,
          global_split.red * stronger.diagnostic[1], 0.00001f);
    if (!(stronger.red > local_split.red + 0.00005f && stronger.diagnostic[3] > 24.0f)) {
        std::fprintf(stderr, "strength two did not increase a supported shadow: %g -> %g, support %g\n",
                     local_split.red, stronger.red, stronger.diagnostic[3]);
        passed = false;
    }
    std::printf("local foreground %.6f before, strength 1: %.6f (%.3fx), "
                "strength 2: %.6f (%.3fx)\n", global_split.red, local_split.red,
                local_split.diagnostic[1], stronger.red, stronger.diagnostic[1]);

    local.local_options[1] = 1.0f;
    const auto map = run(foreground, local, 0, false, Scene::SplitDepth);
    constexpr std::array palette_stops{0.0f, 0.5f, 1.0f, 2.0f, 2.5f};
    constexpr std::array<std::array<float, 3>, 5> palette{{
        {0, 0, 0}, {0, 0, 0.25f}, {0, 0.25f, 0.25f}, {0.25f, 0.25f, 0}, {0.25f, 0, 0},
    }};
    const float stops = std::clamp(std::log2(stronger.diagnostic[1]), 0.0f, 2.5f);
    const auto high = std::lower_bound(palette_stops.begin() + 1, palette_stops.end(), stops);
    const auto upper = high - palette_stops.begin();
    const auto lower = upper - 1;
    const float mix = (stops - palette_stops[lower]) / (palette_stops[upper] - palette_stops[lower]);
    const std::array map_rgb{map.red, map.green, map.blue};
    for (u32 c = 0; c < map_rgb.size(); ++c) {
        check("gain map matches diagnostic stops", map_rgb[c],
              std::lerp(palette[lower][c], palette[upper][c], mix), 0.001f);
    }
    for (u32 i = 4; i < map.state.size(); ++i) {
        check("map leaves global meter unchanged", map.state[i], stronger.state[i], 0.0f);
    }
    const auto sky_map = run(foreground, local, 0, false, Scene::SkyDark);
    check("sky map red", sky_map.red, 0.0f, 0.0f);
    check("sky map green", sky_map.green, 0.0f, 0.0f);
    check("sky map blue", sky_map.blue, 0.0f, 0.0f);
    // Keep a non-neutral camera state to catch stale gain when exposure is switched off.
    const auto active = run(0.0075f);
    Params hold;
    hold.control[0] = 0;
    const auto held = run(0.015f, hold);
    check("held gain is preserved without a new measurement", held.state[5], active.state[5], 0.0f);
    check("held gain is applied", held.red, Float(Half(0.015f)) * active.state[5], 0.00004f);

    local.expose = 0.0f;
    local.control[0] = 0;
    const auto off = run(foreground, local, 0, false, Scene::SplitDepth);
    check("off leaves the camera state untouched", off.state[5], active.state[5], 0.0f);
    check("off bypasses global gain and the local gain map", off.red, Float(Half(foreground)),
          0.0f);
    check("off bypasses the local exposure probe", off.diagnostic[0], -1.0f, 0.0f);

    const auto glare_only = run(0.125f, glare);
    check("glare applies with a stale camera gain", glare_only.red, 0.09375f, 0.0f);
    check("glare alone leaves the camera state untouched", glare_only.state[5], active.state[5],
          0.0f);

    const auto restarted = run(0.03f);
    check("re-enabling starts from a fresh measurement", restarted.state[5], key.state[5], 0.0f);

#ifndef BB_PT_PUBLIC
    const auto grade_params = [](Params params, int style, int strength, int tone) {
        const auto grade = BbSettings::MakePostGrade(style, strength, tone);
        params.grade = grade.grade;
        params.tint = grade.tint;
        return params;
    };
    const auto check_rgb = [&](const char* label, const Result& actual, const Result& expected) {
        check(label, actual.red, expected.red, 0.0f);
        check(label, actual.green, expected.green, 0.0f);
        check(label, actual.blue, expected.blue, 0.0f);
    };
    const auto luminance = [](const Result& result) {
        return 0.2126f * result.red + 0.7152f * result.green + 0.0722f * result.blue;
    };
    constexpr std::array torch{1.0f, 0.5f, 0.125f};
    const auto swatch = [&](float value, Params params) {
        return run(value, params, 0, false, Scene::Uniform, torch);
    };
    const auto base_torch = swatch(0.125f, expired);
    check_rgb("Original bypasses grading", swatch(0.125f, grade_params(expired, 0, 100, 4)),
              base_torch);
    check_rgb("zero grade strength preserves colour",
              swatch(0.125f, grade_params(expired, 4, 0, 4)), base_torch);

    for (int style = 1; style <= 4; ++style) {
        const Params full = grade_params(expired, style, 100, 0);
        const auto full_torch = swatch(0.125f, full);
        const auto half_torch = swatch(0.125f, grade_params(expired, style, 50, 0));
        check("half grade blends red in linear light", half_torch.red,
              std::lerp(base_torch.red, full_torch.red, 0.5f), 0.00013f);
        check("half grade blends green in linear light", half_torch.green,
              std::lerp(base_torch.green, full_torch.green, 0.5f), 0.00007f);
        check("half grade blends blue in linear light", half_torch.blue,
              std::lerp(base_torch.blue, full_torch.blue, 0.5f), 0.00002f);
        if (!(full_torch.red > full_torch.green && full_torch.green > full_torch.blue &&
              full_torch.red / full_torch.blue > 4.0f)) {
            std::fprintf(stderr, "style %d washed out the warm torch swatch\n", style);
            passed = false;
        }
        check_rgb("black stays black", run(0.0f, full), run(0.0f, expired));

        float previous = 0.0f;
        for (const float value : {0.001f, 0.03f, 0.12f, 0.48f, 1.92f, 8.0f, 65504.0f}) {
            const auto graded = run(value, full);
            const float current = luminance(graded);
            if (!(current > previous &&
                  std::max({graded.red, graded.green, graded.blue}) <= 65504.0f)) {
                std::fprintf(stderr, "style %d has invalid or non-increasing luminance at %g: %g\n",
                             style, value, current);
                passed = false;
            }
            previous = current;
        }
    }

    // Below the highlight shoulder Neutral holds luminance fixed. A gray ramp separates
    // that override from each look's own contrast and tint without changing the meter.
    for (int style = 1; style <= 4; ++style) {
        for (float gray : {0.014f, 0.03f, 0.078f, 0.48f}) {
            const auto original = run(gray, expired);
            const auto preset = run(gray, grade_params(expired, style, 100, 0));
            const auto neutral = run(gray, grade_params(expired, style, 100, 2));
            if (gray < 0.12f) {
                check("Neutral preserves luminance below shoulder", luminance(neutral),
                      luminance(original), gray * 0.001f);
            }
            std::printf("Grade %d gray %.3f preset %.6f %.6f %.6f neutral %.6f %.6f %.6f\n",
                        style, original.red, preset.red, preset.green, preset.blue,
                        neutral.red, neutral.green, neutral.blue);
        }
    }

    constexpr s32 grade_split = BbSettings::PostGrade::Split;
    constexpr s32 grade_realism_contrast = BbSettings::PostGrade::StrongRealism;
    const Params realism = grade_params(expired, 1, 100, 0);
    auto realism_contrast = realism;
    realism_contrast.control[2] = grade_realism_contrast;

    // Sample the exposure key, shadows, midtones and shoulder through the real grading dispatch.
    float previous_realism = 0.0f;
    for (const float gray : {0.0005f, 0.001f, 0.002f, 0.004f, 0.008f, 0.014f,
                             0.02f, 0.03f, 0.05f, 0.078f, 0.12f, 0.24f, 0.48f,
                             0.72f, 0.96f, 1.92f, 8.0f, 65504.0f}) {
        const float original = luminance(run(gray, expired));
        const float preset = luminance(run(gray, realism));
        const float experiment = luminance(run(gray, realism_contrast));
        std::printf("Realism contrast gray %g original %.6g preset %.6g experiment %.6g\n",
                    gray, original, preset, experiment);
        if (!(experiment > previous_realism && experiment <= 65504.0f)) {
            std::fprintf(stderr, "Realism contrast has invalid or non-increasing luminance at %g\n",
                         gray);
            passed = false;
        }
        previous_realism = experiment;
        if (gray == 0.0005f || gray == 0.03f) {
            check("Realism contrast preserves deep shadows and the key", experiment, original,
                  gray * 0.001f);
        }
        if ((gray == 0.014f && !(experiment < preset * 0.90f)) ||
            (gray == 0.078f && !(experiment > preset * 1.15f))) {
            std::fprintf(stderr, "Realism contrast did not separate midtones at %g\n", gray);
            passed = false;
        }
    }
    check_rgb("Realism contrast preserves black", run(0.0f, realism_contrast), run(0.0f, expired));

    const auto preset_lamp = swatch(8.0f, realism);
    const auto contrast_lamp = swatch(8.0f, realism_contrast);
    std::printf("Realism contrast warm lamp preset %.6g %.6g %.6g experiment %.6g %.6g %.6g\n",
                preset_lamp.red, preset_lamp.green, preset_lamp.blue,
                contrast_lamp.red, contrast_lamp.green, contrast_lamp.blue);
    if (!(luminance(contrast_lamp) > 1.0f && luminance(contrast_lamp) < luminance(preset_lamp) &&
          contrast_lamp.red > contrast_lamp.green && contrast_lamp.green > contrast_lamp.blue &&
          contrast_lamp.red / contrast_lamp.blue > 4.0f)) {
        std::fputs("Realism contrast should soften bright lamps and retain HDR and warm colour\n",
                   stderr);
        passed = false;
    }

    const auto realism_original = run(0.078f, expired);
    const auto realism_full = run(0.078f, realism_contrast);
    auto realism_half = realism_contrast;
    realism_half.grade[0] = 0.5f;
    check("Realism contrast respects blend", luminance(run(0.078f, realism_half)),
          std::lerp(luminance(realism_original), luminance(realism_full), 0.5f), 0.00007f);
    check_rgb("Realism contrast alone grades the left half",
              run(0.078f, realism_contrast, 0, true), realism_full);
    auto realism_split = realism_contrast;
    realism_split.control[2] |= grade_split;
    check_rgb("Realism contrast split keeps the original on the left",
              run(0.078f, realism_split, 0, true), realism_original);
    check_rgb("Realism contrast split applies the experiment on the right",
              run(0.078f, realism_split), realism_full);

    const Params moonlit = grade_params(expired, 4, 100, 0);
    // Use identical inputs on both sides so the split can only come from the grade.
    for (auto params : {expired, glare, recovery}) {
        auto split = grade_params(params, 4, 100, 0);
        const auto original = run(0.014f, params, 0, true);
        const auto graded = run(0.014f, split);
        split.control[2] = grade_split;
        check_rgb("split keeps original on left", run(0.014f, split, 0, true), original);
        check_rgb("split applies style on right", run(0.014f, split), graded);
    }
    check_rgb("grading runs after glare", run(0.125f, grade_params(glare, 4, 100, 0)),
              run(0.09375f, moonlit));
    const auto shadow = run(0.00375f, moonlit);
    if (!(shadow.blue > shadow.red)) {
        std::fputs("Moonlit did not cool shadows with exposure and glare off\n", stderr);
        passed = false;
    }
    Params neutral_tint = moonlit;
    neutral_tint.tint = {};
    const auto untinted = run(0.00375f, neutral_tint);
    check("zero tint keeps red and green equal", untinted.red, untinted.green, 0.0f);
    check("zero tint keeps blue and green equal", untinted.blue, untinted.green, 0.0f);
    check("tint preserves luminance", luminance(shadow), luminance(untinted), 0.000004f);

    const auto filmic = run(8.0f, grade_params(expired, 4, 100, 3));
    if (!(luminance(filmic) > 1.0f && luminance(filmic) < 8.0f)) {
        std::fputs("Filmic should soften bright highlights and preserve HDR\n", stderr);
        passed = false;
    }
    const auto neutral_tone = run(0.0075f, grade_params(expired, 4, 100, 2));
    const auto contrast_tone = run(0.0075f, grade_params(expired, 4, 100, 4));
    if (!(luminance(contrast_tone) < luminance(neutral_tone))) {
        std::fputs("High Contrast should deepen values below the exposure key\n", stderr);
        passed = false;
    }

    const auto graded_meter = run(0.0075f, grade_params(recovery, 4, 100, 1), 1);
    for (u32 i = 4; i < graded_meter.state.size(); ++i) {
        check("grading leaves global meter unchanged", graded_meter.state[i],
              recovered_shadow.state[i], 0.0f);
    }
    const auto graded_recovery = run(recovered_shadow.red, grade_params(expired, 4, 100, 1));
    check("grading runs after exposure and shadow recovery", graded_meter.red,
          graded_recovery.red, 0.00002f);
    local.expose = 1.0f;
    local.control[0] = 1;
    const auto graded_map = run(foreground, grade_params(local, 4, 100, 4), 0, false,
                                Scene::SplitDepth);
    check_rgb("gain map bypasses grading", graded_map, map);
    for (u32 i = 0; i < graded_map.diagnostic.size(); ++i) {
        check("grading preserves the local exposure probe", graded_map.diagnostic[i],
              map.diagnostic[i], 0.0f);
    }
#endif

    if (!CheckVk("wait for device idle", device.waitIdle(d))) {
        return 1;
    }
    if (passed) {
        std::puts("RT exposure shader: all checks passed");
    }
    return passed ? 0 : 1;
}
