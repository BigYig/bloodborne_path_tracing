// SPDX-License-Identifier: GPL-2.0-or-later
// Run the production light-table scan and check the material rows path tracing consumes.
#include <array>
#include <cstdio>
#include <limits>
#include <memory>

#include "video_core/host_shaders/rt_baked_scan_comp.h"
#include "video_core/renderer_vulkan/rt_buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace {

using Vec = std::array<float, 4>;

struct Params {
    std::array<Vec, 3> inv_view{};
    Vec proj{};
    Vec sun{0, 1, 0, 0};
    Vec sun_scale{};
    std::array<float, 2> size{}, jitter{};
    std::array<s32, 2> grid{}, probe{};
};
static_assert(sizeof(Params) == 128);

bool CheckVk(const char* operation, vk::Result result) {
    if (result == vk::Result::eSuccess) {
        return true;
    }
    std::fprintf(stderr, "RT camera light: %s failed (%d)\n", operation, int(result));
    return false;
}

} // namespace

int main() {
    using namespace Vulkan;
    Instance instance(0, false);
    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    const auto get_instance_proc = loader.getProcAddress<PFN_vkGetInstanceProcAddr>(
        "vkGetInstanceProcAddr");
    if (!get_instance_proc) {
        std::fputs("RT camera light: Vulkan loader entry point unavailable\n", stderr);
        return 1;
    }
    d.init(get_instance_proc);
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());
    const auto device = instance.GetDevice();
    Scheduler scheduler(instance);
    constexpr u32 first_vec = 3, class_count = 6, stride = 18;
    using Table = std::array<Vec, first_vec + class_count * stride>;
    using Output = std::array<Vec, 4 + 3 * 256>;
    auto input = RtBuffer::Create(instance, sizeof(Table), {}, RtBuffer::Memory::Readback);
    auto output = RtBuffer::Create(instance, sizeof(Output), {}, RtBuffer::Memory::Readback);
    if (!input || !output) {
        std::fputs("RT camera light: buffer allocation failed\n", stderr);
        return 1;
    }

    constexpr auto compute = vk::ShaderStageFlagBits::eCompute;
    constexpr auto storage = vk::DescriptorType::eStorageBuffer;
    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
        {0, storage, 1, compute}, {1, storage, 1, compute},
    }};
    auto [descriptor_result, descriptors] = device.createDescriptorSetLayoutUnique(
        {.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
         .bindingCount = u32(bindings.size()), .pBindings = bindings.data()}, nullptr, d);
    if (!CheckVk("create descriptors", descriptor_result)) {
        return 1;
    }
    const vk::PushConstantRange push{compute, 0, sizeof(Params)};
    auto [layout_result, layout] = device.createPipelineLayoutUnique(
        {.setLayoutCount = 1, .pSetLayouts = &*descriptors, .pushConstantRangeCount = 1,
         .pPushConstantRanges = &push}, nullptr, d);
    auto [module_result, module] = device.createShaderModuleUnique(
        {.codeSize = sizeof(RT_BAKED_SCAN_COMP), .pCode = RT_BAKED_SCAN_COMP}, nullptr, d);
    if (!CheckVk("create pipeline layout", layout_result) ||
        !CheckVk("create shader module", module_result)) {
        return 1;
    }
    auto [pipeline_result, pipeline] = device.createComputePipelineUnique(
        {}, {.stage = {.stage = compute, .module = *module, .pName = "main"},
             .layout = *layout}, nullptr, d);
    if (!CheckVk("create pipeline", pipeline_result)) {
        return 1;
    }
    const vk::DescriptorBufferInfo input_info{input->buffer, 0, input->size};
    const vk::DescriptorBufferInfo output_info{output->buffer, 0, output->size};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = storage, .pBufferInfo = &input_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = storage, .pBufferInfo = &output_info},
    }};
    auto& table = *static_cast<Table*>(input->mapped);
    auto& out = *static_cast<Output*>(output->mapped);
    table = {};
    out = {};
    const auto scan = [&](s32 flags, s32 count = class_count) {
        Params params;
        params.grid = {first_vec * 4, count};
        params.probe[0] = flags;
        const auto cmd = scheduler.CommandBuffer();
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline, d);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes, d);
        cmd.pushConstants(*layout, compute, 0, sizeof(params), &params, d);
        cmd.dispatch(1, 1, 1, d);
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier}, d);
        scheduler.Finish();
    };
    const auto row = [&](u32 material, u32 vec) -> Vec& {
        return table[first_vec + material * stride + vec];
    };
    bool passed = true;
    const auto check = [&](const char* label, const Vec& actual, const Vec& expected) {
        if (actual != expected) {
            std::fprintf(stderr, "%s: [%g %g %g %g], expected [%g %g %g %g]\n", label,
                         actual[0], actual[1], actual[2], actual[3],
                         expected[0], expected[1], expected[2], expected[3]);
            passed = false;
        }
    };

    const Vec moon{1, 1, 1, 0};
    const Vec moon_dir{0, 1, 0, 50};
    const Vec fill{0.125f, 0.125f, 0.125f, 0};
    const Vec strong{2, 3, 4, 0};
    const Vec no_moon{0.125f, 0.125f, 0.125f, 0};
    const Vec weak{0.5f, 0.5f, 0.5f, 0};
    const Vec strong_dir{1, 0, 0, 20};
    const Vec other_dir{0, 0, 1, 8};
    const Vec specular{0.5f, 0.25f, 0.125f, 0};
    row(0, 0) = row(1, 0) = moon_dir;
    row(0, 4) = row(1, 4) = moon;
    row(0, 8) = specular;
    row(0, 1) = row(1, 1) = row(3, 1) = strong_dir;
    row(0, 5) = fill;
    row(1, 5) = strong;
    row(1, 9) = row(2, 9) = specular;
    row(2, 1) = other_dir;
    row(2, 5) = no_moon;
    // An empty light and a diffuse row with no direction must leave no camera light.
    row(4, 5) = strong;
    row(5, 0) = moon_dir;
    row(5, 1) = {2, 0, 0, 20};
    row(5, 4) = moon;
    row(5, 5) = weak;
    table[0] = {7, 8, 9, 10};

    scan(1);
    check("aligned table prefix", table[0], {7, 8, 9, 10});
    check("moon header", out[0], {1, 1, 1, 1});
    check("world fill header", out[1], {0.125f, 0.125f, 0.125f, 1});
    check("camera removal header", out[2], {});
    check("moon specular header", out[3], {0.5f, 0.25f, 0.125f, 50});
    check("world fill edited", row(0, 5), {});
    check("world fill excluded", out[4], {});
    check("strong light direction and exponent", out[7], strong_dir);
    check("strong light diffuse", out[8], strong);
    check("strong light specular", out[9], specular);
    check("no-moon light direction and exponent", out[10], other_dir);
    check("no-moon light diffuse", out[11], no_moon);
    check("no-moon light specular", out[12], specular);
    check("empty light", out[13], {});
    check("invalid direction", out[16], {});

    check("weak light direction normalized", out[19], strong_dir);
    check("weak light with moon retained", out[20], weak);

    row(1, 5) = {};
    scan(0);
    check("specular-only light kept", out[9], specular);
    row(1, 9) = {};
    scan(0);
    check("stale direction cleared", out[7], {});
    check("stale diffuse cleared", out[8], {});
    check("stale specular cleared", out[9], {});
    check("neighbouring class survives", out[11], no_moon);

    row(1, 5) = strong;
    row(1, 9) = specular;
    scan(2);
    check("camera removal header", out[2], {2, 3, 4, 1});
    check("removed camera diffuse", row(1, 5), {});
    check("removed camera specular", row(1, 9), {});
    check("moon retained during removal", out[0], {1, 1, 1, 1});
    scan(0, 0);
    check("empty scan retains moon header", out[0], {1, 1, 1, 1});
    check("empty scan resets fill header", out[1], {});
    check("empty scan resets removal header", out[2], {});

    const Vec ordinary_sun{0.876f, 1.114f, 1.575f, 0.0f};
    const Vec dim_sun{0.7f, 0.9f, 1.25f, 0.0f};
    const Vec spike_sun{3.749f, 6.0f, 6.0f, 0.0f};
    const Vec intermediate_sun{2.0f, 3.0f, 3.0f, 0.0f};
    const Vec ordinary_spec{0.125f, 0.25f, 0.5f, 0.0f};
    const Vec spike_spec{2.0f, 3.0f, 4.0f, 0.0f};
    const auto with_w = [](Vec rgb, float w) {
        rgb[3] = w;
        return rgb;
    };
    const auto set_sun = [&](u32 material, const Vec& rgb, const Vec& spec, float exponent) {
        row(material, 0) = with_w(moon_dir, exponent);
        row(material, 4) = rgb;
        row(material, 8) = spec;
    };
    table = {};
    set_sun(0, ordinary_sun, ordinary_spec, 2.0f);
    set_sun(1, dim_sun, {}, 8.0f);
    set_sun(2, spike_sun, spike_spec, 50.0f);
    scan(0);
    check("stable sun selects brightest lower match", out[0], with_w(ordinary_sun, 1.0f));
    check("stable sun uses matching specular and exponent", out[3], with_w(ordinary_spec, 2.0f));

    set_sun(0, spike_sun, spike_spec, 50.0f);
    set_sun(2, ordinary_sun, ordinary_spec, 2.0f);
    scan(0);
    check("reordered sun retains lower match", out[0], with_w(ordinary_sun, 1.0f));
    check("reordered lower match keeps its specular", out[3], with_w(ordinary_spec, 2.0f));

    row(0, 4) = {};
    scan(0);
    check("removing spike retains the stable result", out[0], with_w(ordinary_sun, 1.0f));
    set_sun(0, spike_sun, spike_spec, 50.0f);
    scan(0);
    check("returning spike retains the stable result", out[0], with_w(ordinary_sun, 1.0f));

    set_sun(3, intermediate_sun, {}, 5.0f);
    set_sun(4, dim_sun, {}, 8.0f);
    scan(0);
    check("intermediate match retains raw selection", out[0], with_w(spike_sun, 1.0f));
    check("raw fallback keeps its own specular and exponent", out[3], with_w(spike_spec, 50.0f));
    row(3, 4) = {};
    row(4, 4) = {};
    row(1, 4) = {};
    scan(0);
    check("one dim match is insufficient", out[0], with_w(spike_sun, 1.0f));
    set_sun(1, dim_sun, {}, 8.0f);
    set_sun(3, spike_sun, spike_spec, 50.0f);
    scan(0);
    check("two dim matches without a strict majority retain raw", out[0], with_w(spike_sun, 1.0f));

    table = {};
    set_sun(0, {std::numeric_limits<float>::infinity(), 1, 1, 0}, {}, 2.0f);
    set_sun(1, ordinary_sun, ordinary_spec, 2.0f);
    row(1, 0) = {0, 0, 0, 2};
    set_sun(2, {-1, -1, -1, 0}, {}, 2.0f);
    scan(0);
    check("no valid sun retains diffuse header", out[0], with_w(spike_sun, 1.0f));
    check("no valid sun retains specular header", out[3], with_w(spike_spec, 50.0f));

    if (!CheckVk("wait for device idle", device.waitIdle(d))) {
        return 1;
    }
    if (passed) {
        std::puts("RT camera light shader: all checks passed");
    }
    return passed ? 0 : 1;
}
