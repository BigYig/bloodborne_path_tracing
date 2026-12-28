// SPDX-License-Identifier: GPL-2.0-or-later
#ifdef BB_NRD

#include "video_core/renderer_vulkan/rt_nrd.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <vector>

#include <NRD.h>
#include <vk_mem_alloc.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Vulkan {
namespace {

using Resource = nrd::ResourceType;
using Format = vk::Format;
using Descriptor = vk::DescriptorType;
using Stage = vk::PipelineStageFlagBits2;
using Access = vk::AccessFlagBits2;

constexpr nrd::Identifier DenoiserId = 0;
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr auto ImageUsage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage;
constexpr auto ShaderAccess = Access::eShaderRead | Access::eShaderWrite;
constexpr std::array ExternalFormats{
    std::pair{Resource::IN_MV, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::IN_NORMAL_ROUGHNESS, Format::eA2B10G10R10UnormPack32},
    std::pair{Resource::IN_VIEWZ, Format::eR32Sfloat},
    std::pair{Resource::IN_DIFF_SH0, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::IN_DIFF_SH1, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::OUT_DIFF_SH0, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::OUT_DIFF_SH1, Format::eR16G16B16A16Sfloat},
};
constexpr std::array SpecularFormats{
    ExternalFormats[0],
    ExternalFormats[1],
    ExternalFormats[2],
    std::pair{Resource::IN_SPEC_SH0, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::IN_SPEC_SH1, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::OUT_SPEC_SH0, Format::eR16G16B16A16Sfloat},
    std::pair{Resource::OUT_SPEC_SH1, Format::eR16G16B16A16Sfloat},
};

Format PoolFormat(nrd::Format format) {
    switch (format) {
    case nrd::Format::R8_UNORM:
        return Format::eR8Unorm;
    case nrd::Format::R8_UINT:
        return Format::eR8Uint;
    case nrd::Format::R16_UINT:
        return Format::eR16Uint;
    case nrd::Format::R16_SFLOAT:
        return Format::eR16Sfloat;
    case nrd::Format::R32_SFLOAT:
        return Format::eR32Sfloat;
    case nrd::Format::R32_UINT:
        return Format::eR32Uint;
    case nrd::Format::RGBA16_SFLOAT:
        return Format::eR16G16B16A16Sfloat;
    case nrd::Format::R10_G10_B10_A2_UNORM:
        return Format::eA2B10G10R10UnormPack32;
    default:
        return Format::eUndefined;
    }
}

void Barrier(vk::CommandBuffer cmd, vk::PipelineStageFlags2 src_stage,
             vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
             vk::AccessFlags2 dst_access) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
    };
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

} // namespace

struct RtNrd::Impl {
    struct Image {
        VkImage image{};
        VmaAllocation allocation{};
        vk::ImageView view{};
    };

    struct CachedSet {
        std::vector<vk::ImageView> views;
        vk::DescriptorSet set{};
    };

    struct Pipeline {
        vk::DescriptorSetLayout resources{};
        vk::PipelineLayout layout{};
        vk::Pipeline pipeline{};
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        std::vector<CachedSet> sets;
    };

    Impl(vk::PhysicalDevice physical_device_, vk::Device device_, VmaAllocator_T* allocator_,
         bool half_, NrdSignal signal_)
        : physical_device{physical_device_}, device{device_}, allocator{allocator_},
          half{half_ && signal_ == NrdSignal::Diffuse}, signal{signal_},
          external_formats{signal_ == NrdSignal::Specular ? SpecularFormats : ExternalFormats} {}
    ~Impl();

    bool Fail(const char* message) {
        if (!error) {
            error = message;
            std::printf("RT NRD: %s\n", error);
        }
        return false;
    }
    bool Load();
    bool ConfigureDenoiser(bool narrow);
    bool Initialize();
    bool CreateImage(Image& image, Format format, std::uint32_t downsample = 1);
    bool CreatePipeline(Pipeline& pipeline, const nrd::PipelineDesc& desc);
    const Image* FindImage(const nrd::ResourceDesc& resource) const;
    vk::DescriptorSet Resources(Pipeline& pipeline, const nrd::DispatchDesc& dispatch);

    vk::PhysicalDevice physical_device;
    vk::Device device;
    VmaAllocator_T* allocator;
    bool half;
    NrdSignal signal;
    const decltype(ExternalFormats)& external_formats;
#ifdef _WIN32
    HMODULE module{};
#endif
    decltype(&nrd::DestroyInstance) destroy_instance{};
    decltype(&nrd::SetCommonSettings) set_common{};
    decltype(&nrd::SetDenoiserSettings) set_denoiser{};
    decltype(&nrd::GetComputeDispatches) get_dispatches{};
    nrd::Instance* instance{};
    const nrd::InstanceDesc* desc{};
    nrd::SPIRVBindingOffsets offsets{};
    const char* error{};
    vk::Extent2D extent{};
    bool initialized{};
    bool narrow_prepass{};

    std::array<Image, ExternalFormats.size()> external;
    std::vector<Image> permanent_pool;
    std::vector<Image> transient_pool;
    std::vector<Pipeline> pipelines;
    std::vector<vk::Sampler> samplers;
    vk::DescriptorPool pool{};
    vk::DescriptorSetLayout constants_layout{};
    vk::DescriptorSet constants_set{};
    VkBuffer constants{};
    VmaAllocation constants_allocation{};
};

RtNrd::Impl::~Impl() {
    for (auto& pipeline : pipelines) {
        device.destroyPipeline(pipeline.pipeline);
        device.destroyPipelineLayout(pipeline.layout);
        device.destroyDescriptorSetLayout(pipeline.resources);
    }
    device.destroyDescriptorPool(pool);
    device.destroyDescriptorSetLayout(constants_layout);
    for (auto sampler : samplers) {
        device.destroySampler(sampler);
    }
    if (constants) {
        vmaDestroyBuffer(allocator, constants, constants_allocation);
    }
    const auto destroy_images = [&](auto& images) {
        for (auto& image : images) {
            device.destroyImageView(image.view);
            if (image.image) {
                vmaDestroyImage(allocator, image.image, image.allocation);
            }
        }
    };
    destroy_images(external);
    destroy_images(permanent_pool);
    destroy_images(transient_pool);
    if (instance) {
        destroy_instance(*instance);
    }
#ifdef _WIN32
    if (module) {
        FreeLibrary(module);
    }
#endif
}

bool RtNrd::Impl::Load() {
#ifdef _WIN32
    // Use only the DLL beside the running executable. The dependency search also excludes CWD.
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(),
                                           static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) {
        return Fail("could not find the executable path");
    }
    executable.resize(length);
    const auto path = std::filesystem::path(executable).parent_path() / L"NRD.dll";
    module = LoadLibraryExW(path.c_str(), nullptr,
                            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        return Fail("could not load NRD.dll beside the executable");
    }
    const auto library_desc =
        reinterpret_cast<decltype(&nrd::GetLibraryDesc)>(GetProcAddress(module, "GetLibraryDesc"));
    const auto create =
        reinterpret_cast<decltype(&nrd::CreateInstance)>(GetProcAddress(module, "CreateInstance"));
    destroy_instance = reinterpret_cast<decltype(destroy_instance)>(
        GetProcAddress(module, "DestroyInstance"));
    const auto instance_desc = reinterpret_cast<decltype(&nrd::GetInstanceDesc)>(
        GetProcAddress(module, "GetInstanceDesc"));
    set_common = reinterpret_cast<decltype(set_common)>(GetProcAddress(module, "SetCommonSettings"));
    set_denoiser = reinterpret_cast<decltype(set_denoiser)>(
        GetProcAddress(module, "SetDenoiserSettings"));
    get_dispatches = reinterpret_cast<decltype(get_dispatches)>(
        GetProcAddress(module, "GetComputeDispatches"));
    if (!library_desc || !create || !destroy_instance || !instance_desc || !set_common ||
        !set_denoiser || !get_dispatches) {
        return Fail("NRD.dll is missing required entry points");
    }
    const auto* library = library_desc();
    if (!library || library->versionMajor != NRD_VERSION_MAJOR ||
        library->versionMinor != NRD_VERSION_MINOR || library->versionBuild != NRD_VERSION_BUILD ||
        library->normalEncoding != nrd::NormalEncoding::R10_G10_B10_A2_UNORM ||
        library->roughnessEncoding != nrd::RoughnessEncoding::LINEAR) {
        return Fail("NRD.dll version or normal/roughness encoding is unsupported");
    }
    offsets = library->spirvBindingOffsets;

    const nrd::DenoiserDesc denoiser{
        DenoiserId, signal == NrdSignal::Specular ? nrd::Denoiser::REBLUR_SPECULAR_SH
                                                  : nrd::Denoiser::REBLUR_DIFFUSE_SH,
    };
    const nrd::InstanceCreationDesc creation{.denoisers = &denoiser, .denoisersNum = 1};
    if (create(creation, instance) != nrd::Result::SUCCESS || !instance) {
        return Fail("could not create REBLUR SH instance");
    }
    if (!ConfigureDenoiser(false)) {
        return false;
    }
    desc = instance_desc(*instance);
    if (!desc || !desc->constantBufferMaxDataSize || desc->constantBufferMaxDataSize > 65536 ||
        desc->constantBufferMaxDataSize % 4 || desc->resourcesSpaceIndex != 0 ||
        desc->constantBufferAndSamplersSpaceIndex != 1) {
        return Fail("NRD.dll returned incompatible descriptor spaces or constants");
    }
    return true;
#else
    return Fail("loading the NRD runtime requires Windows");
#endif
}

bool RtNrd::Impl::ConfigureDenoiser(bool narrow) {
    nrd::ReblurSettings settings{};
    // The trace selects the even x ^ y ^ frame parity, which NRD calls black.
    if (half) {
        settings.checkerboardMode = nrd::CheckerboardMode::BLACK;
    }
    if (signal == NrdSignal::Specular) {
        // Each reflection cell already combines rays over a 2x2 pixel footprint. Keep the
        // filter local so the spatial passes preserve narrow reflected features.
        settings.specularPrepassBlurRadius = 2.0f;
        settings.maxBlurRadius = 4.0f;
    } else if (narrow) {
        settings.diffusePrepassBlurRadius = 10.0f;
    }
    if (set_denoiser(*instance, DenoiserId, &settings) != nrd::Result::SUCCESS) {
        return Fail("could not configure REBLUR SH");
    }
    narrow_prepass = narrow;
    return true;
}

bool RtNrd::Impl::CreateImage(Image& image, Format format, std::uint32_t downsample) {
    if (!downsample || format == Format::eUndefined) {
        return Fail("unsupported NRD texture description");
    }
    // REBLUR writes untyped storage images. Its stabilization pass also reads motion
    // through a storage view, which requires per-format support on Vulkan 1.3.
    using Feature = vk::FormatFeatureFlagBits2;
    auto required = Feature::eStorageImage | Feature::eSampledImage |
                    Feature::eStorageWriteWithoutFormat;
    if (format == Format::eR16G16B16A16Sfloat) {
        required |= Feature::eStorageReadWithoutFormat;
    }
    vk::FormatProperties3 formats{};
    vk::FormatProperties2 properties{.pNext = &formats};
    physical_device.getFormatProperties2(format, &properties);
    if ((formats.optimalTilingFeatures & required) != required) {
        return Fail("a required NRD texture format is unavailable");
    }
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(format),
        .extent = {(extent.width + downsample - 1) / downsample,
                   (extent.height + downsample - 1) / downsample, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = static_cast<VkImageUsageFlags>(ImageUsage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(allocator, &info, &allocation, &image.image, &image.allocation, nullptr) !=
        VK_SUCCESS) {
        return Fail("could not allocate NRD texture");
    }
    const auto result = device.createImageView({
        .image = image.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    });
    image.view = result.value;
    return result.result == vk::Result::eSuccess || Fail("could not create NRD texture view");
}

bool RtNrd::Impl::CreatePipeline(Pipeline& pipeline, const nrd::PipelineDesc& shader) {
    for (std::uint32_t i = 0; i < shader.resourceRangesNum; ++i) {
        const auto& range = shader.resourceRanges[i];
        const bool sampled = range.descriptorType == nrd::DescriptorType::TEXTURE;
        if (!sampled && range.descriptorType != nrd::DescriptorType::STORAGE_TEXTURE) {
            return Fail("unsupported NRD resource descriptor");
        }
        const std::uint32_t base = desc->resourcesBaseRegisterIndex +
                                   (sampled ? offsets.textureOffset
                                            : offsets.storageTextureAndBufferOffset);
        for (std::uint32_t j = 0; j < range.descriptorsNum; ++j) {
            pipeline.bindings.push_back({
                .binding = base + j,
                .descriptorType = sampled ? Descriptor::eSampledImage : Descriptor::eStorageImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }
    }
    const auto resources = device.createDescriptorSetLayout({
        .bindingCount = static_cast<std::uint32_t>(pipeline.bindings.size()),
        .pBindings = pipeline.bindings.data(),
    });
    pipeline.resources = resources.value;
    if (resources.result != vk::Result::eSuccess) {
        return Fail("could not create NRD image descriptor layout");
    }
    const std::array layouts{pipeline.resources, constants_layout};
    const auto layout = device.createPipelineLayout({
        .setLayoutCount = static_cast<std::uint32_t>(layouts.size()),
        .pSetLayouts = layouts.data(),
    });
    pipeline.layout = layout.value;
    if (layout.result != vk::Result::eSuccess) {
        return Fail("could not create NRD pipeline layout");
    }
    const auto& spirv = shader.computeShaderSPIRV;
    if (!spirv.bytecode || !spirv.size || spirv.size % sizeof(std::uint32_t)) {
        return Fail("NRD.dll does not contain valid Vulkan bytecode");
    }
    std::vector<std::uint32_t> code(spirv.size / sizeof(std::uint32_t));
    std::memcpy(code.data(), spirv.bytecode, spirv.size);
    const auto module = device.createShaderModule({.codeSize = spirv.size, .pCode = code.data()});
    if (module.result != vk::Result::eSuccess) {
        return Fail("could not create NRD shader module");
    }
    const auto compute = device.createComputePipeline({}, {
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = module.value,
            .pName = desc->shaderEntryPoint,
        },
        .layout = pipeline.layout,
    });
    device.destroyShaderModule(module.value);
    pipeline.pipeline = compute.value;
    return compute.result == vk::Result::eSuccess || Fail("could not create NRD compute pipeline");
}

bool RtNrd::Impl::Initialize() {
    if (!Load()) {
        return false;
    }
    const auto features = physical_device.getFeatures();
    if (!features.shaderStorageImageExtendedFormats || !features.shaderStorageImageReadWithoutFormat ||
        !features.shaderStorageImageWriteWithoutFormat) {
        return Fail("required Vulkan storage image features are unavailable");
    }

    const VkBufferCreateInfo buffer_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = desc->constantBufferMaxDataSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateBuffer(allocator, &buffer_info, &allocation, &constants, &constants_allocation,
                        nullptr) != VK_SUCCESS) {
        return Fail("could not allocate NRD constants");
    }

    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    bindings.push_back({
        .binding = offsets.constantBufferOffset + desc->constantBufferRegisterIndex,
        .descriptorType = Descriptor::eUniformBuffer,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    });
    samplers.resize(desc->samplersNum);
    for (std::uint32_t i = 0; i < desc->samplersNum; ++i) {
        const auto filter = desc->samplers[i] == nrd::Sampler::NEAREST_CLAMP
                                ? vk::Filter::eNearest
                                : vk::Filter::eLinear;
        const auto sampler = device.createSampler({
            .magFilter = filter,
            .minFilter = filter,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        });
        samplers[i] = sampler.value;
        if (sampler.result != vk::Result::eSuccess) {
            return Fail("could not create NRD sampler");
        }
        bindings.push_back({
            .binding = offsets.samplerOffset + desc->samplersBaseRegisterIndex + i,
            .descriptorType = Descriptor::eSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .pImmutableSamplers = &samplers[i],
        });
    }
    const auto constants_result = device.createDescriptorSetLayout({
        .bindingCount = static_cast<std::uint32_t>(bindings.size()),
        .pBindings = bindings.data(),
    });
    constants_layout = constants_result.value;
    if (constants_result.result != vk::Result::eSuccess) {
        return Fail("could not create NRD constants descriptor layout");
    }

    // Image sets are immutable and reused whenever NRD supplies the same ordered resources.
    // Reserve room for the ping-pong and reset variants as well as the steady-state dispatches.
    const auto& limits = desc->descriptorPoolDesc;
    const std::uint32_t set_count = 4 * limits.setsMaxNum;
    const std::array sizes{
        vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eSampler, desc->samplersNum},
        vk::DescriptorPoolSize{Descriptor::eSampledImage, set_count * limits.perSetTexturesMaxNum},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, set_count * limits.perSetStorageTexturesMaxNum},
    };
    const auto pool_result = device.createDescriptorPool({
        .maxSets = set_count + 1,
        .poolSizeCount = static_cast<std::uint32_t>(sizes.size()),
        .pPoolSizes = sizes.data(),
    });
    pool = pool_result.value;
    if (pool_result.result != vk::Result::eSuccess) {
        return Fail("could not create NRD descriptor pool");
    }
    const vk::DescriptorSetAllocateInfo alloc_info{
        .descriptorPool = pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &constants_layout,
    };
    if (device.allocateDescriptorSets(&alloc_info, &constants_set) != vk::Result::eSuccess) {
        return Fail("could not allocate NRD constant descriptor");
    }
    const vk::DescriptorBufferInfo buffer{constants, 0, desc->constantBufferMaxDataSize};
    const vk::WriteDescriptorSet write{
        .dstSet = constants_set,
        .dstBinding = offsets.constantBufferOffset + desc->constantBufferRegisterIndex,
        .descriptorCount = 1,
        .descriptorType = Descriptor::eUniformBuffer,
        .pBufferInfo = &buffer,
    };
    device.updateDescriptorSets(write, {});

    pipelines.resize(desc->pipelinesNum);
    for (std::uint32_t i = 0; i < pipelines.size(); ++i) {
        if (!CreatePipeline(pipelines[i], desc->pipelines[i])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < external.size(); ++i) {
        if (!CreateImage(external[i], external_formats[i].second)) {
            return false;
        }
    }
    const auto create_internal = [&](std::vector<Image>& images, const nrd::TextureDesc* textures,
                                     std::uint32_t count) {
        images.resize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (!CreateImage(images[i], PoolFormat(textures[i].format), textures[i].downsampleFactor)) {
                return false;
            }
        }
        return true;
    };
    return create_internal(permanent_pool, desc->permanentPool, desc->permanentPoolSize) &&
           create_internal(transient_pool, desc->transientPool, desc->transientPoolSize);
}

const RtNrd::Impl::Image* RtNrd::Impl::FindImage(const nrd::ResourceDesc& resource) const {
    switch (resource.type) {
    case Resource::PERMANENT_POOL:
        return resource.indexInPool < permanent_pool.size() ? &permanent_pool[resource.indexInPool]
                                                            : nullptr;
    case Resource::TRANSIENT_POOL:
        return resource.indexInPool < transient_pool.size() ? &transient_pool[resource.indexInPool]
                                                            : nullptr;
    default:
        for (std::size_t i = 0; i < external.size(); ++i) {
            if (external_formats[i].first == resource.type) {
                return &external[i];
            }
        }
        return nullptr;
    }
}

vk::DescriptorSet RtNrd::Impl::Resources(Pipeline& pipeline, const nrd::DispatchDesc& dispatch) {
    if (dispatch.resourcesNum != pipeline.bindings.size()) {
        Fail("NRD dispatch resource count differs from its pipeline layout");
        return {};
    }
    std::vector<vk::ImageView> views;
    views.reserve(dispatch.resourcesNum);
    for (std::uint32_t i = 0; i < dispatch.resourcesNum; ++i) {
        const auto& resource = dispatch.resources[i];
        const auto* image = FindImage(resource);
        const auto expected = pipeline.bindings[i].descriptorType == Descriptor::eSampledImage
                                  ? nrd::DescriptorType::TEXTURE
                                  : nrd::DescriptorType::STORAGE_TEXTURE;
        if (!image || resource.descriptorType != expected) {
            Fail("NRD requested an unsupported dispatch resource");
            return {};
        }
        views.push_back(image->view);
    }
    for (const auto& cached : pipeline.sets) {
        if (cached.views == views) {
            return cached.set;
        }
    }

    vk::DescriptorSet set{};
    const vk::DescriptorSetAllocateInfo info{
        .descriptorPool = pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &pipeline.resources,
    };
    if (device.allocateDescriptorSets(&info, &set) != vk::Result::eSuccess) {
        Fail("could not allocate NRD image descriptor set");
        return {};
    }

    std::vector<vk::DescriptorImageInfo> images(views.size());
    std::vector<vk::WriteDescriptorSet> writes(views.size());
    for (std::size_t i = 0; i < views.size(); ++i) {
        images[i] = {.imageView = views[i], .imageLayout = vk::ImageLayout::eGeneral};
        writes[i] = {
            .dstSet = set,
            .dstBinding = pipeline.bindings[i].binding,
            .descriptorCount = 1,
            .descriptorType = pipeline.bindings[i].descriptorType,
            .pImageInfo = &images[i],
        };
    }
    device.updateDescriptorSets(writes, {});
    pipeline.sets.push_back({std::move(views), set});
    return set;
}

RtNrd::RtNrd(vk::PhysicalDevice physical_device, vk::Device device, VmaAllocator_T* allocator,
             bool half, NrdSignal signal)
    : impl{std::make_unique<Impl>(physical_device, device, allocator, half, signal)} {}

RtNrd::~RtNrd() = default;

bool RtNrd::Prepare(vk::CommandBuffer cmd, std::uint32_t width, std::uint32_t height) {
    if (impl->error) {
        return false;
    }
    if (impl->initialized) {
        if (impl->extent != vk::Extent2D{width, height}) {
            return impl->Fail("extent changed without recreating NRD");
        }
        Barrier(cmd, Stage::eComputeShader, ShaderAccess, Stage::eComputeShader, ShaderAccess);
        return true;
    }
    if (!width || !height || width > std::numeric_limits<std::uint16_t>::max() ||
        height > std::numeric_limits<std::uint16_t>::max()) {
        return impl->Fail("unsupported NRD texture extent");
    }
    impl->extent = {width, height};
    if (!impl->Initialize()) {
        return false;
    }
    std::vector<vk::ImageMemoryBarrier2> transitions;
    const auto add_transitions = [&](const auto& images) {
        for (const auto& image : images) {
            transitions.push_back({
                .dstStageMask = Stage::eComputeShader,
                .dstAccessMask = ShaderAccess,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image.image,
                .subresourceRange = ColorRange,
            });
        }
    };
    add_transitions(impl->external);
    add_transitions(impl->permanent_pool);
    add_transitions(impl->transient_pool);
    cmd.pipelineBarrier2({
        .imageMemoryBarrierCount = static_cast<std::uint32_t>(transitions.size()),
        .pImageMemoryBarriers = transitions.data(),
    });
    impl->initialized = true;
    return true;
}

bool RtNrd::Run(vk::CommandBuffer cmd, const nrd::CommonSettings& settings, bool narrow_prepass) {
    if (impl->error || !impl->initialized) {
        return false;
    }
    if (settings.enableValidation || settings.isHistoryConfidenceAvailable ||
        settings.isDisocclusionThresholdMixAvailable) {
        return impl->Fail("NRD optional input or output was requested without a texture");
    }
    auto common = settings;
    if (narrow_prepass != impl->narrow_prepass) {
        if (!impl->ConfigureDenoiser(narrow_prepass)) {
            return false;
        }
        // Clear history so frames filtered with the old radius do not affect the comparison.
        common.accumulationMode = nrd::AccumulationMode::CLEAR_AND_RESTART;
    }
    if (impl->set_common(*impl->instance, common) != nrd::Result::SUCCESS) {
        return impl->Fail("NRD rejected common settings");
    }
    const nrd::DispatchDesc* dispatches{};
    std::uint32_t count{};
    if (impl->get_dispatches(*impl->instance, &DenoiserId, 1, dispatches, count) !=
            nrd::Result::SUCCESS ||
        !dispatches || !count) {
        return impl->Fail("NRD did not provide compute dispatches");
    }

    // Validate and fetch every set before recording work so a failure leaves the renderer
    // free to use its normal fallback. NRD supplies the pool indices for each ping-pong phase.
    std::vector<vk::DescriptorSet> sets(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& dispatch = dispatches[i];
        if (dispatch.pipelineIndex >= impl->pipelines.size() || !dispatch.gridWidth ||
            !dispatch.gridHeight || dispatch.constantBufferDataSize > impl->desc->constantBufferMaxDataSize ||
            dispatch.constantBufferDataSize % 4 ||
            (dispatch.constantBufferDataSize && !dispatch.constantBufferData)) {
            return impl->Fail("NRD returned an invalid compute dispatch");
        }
        sets[i] = impl->Resources(impl->pipelines[dispatch.pipelineIndex], dispatch);
        if (!sets[i]) {
            return false;
        }
    }

    bool constants_written = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& dispatch = dispatches[i];
        const auto& pipeline = impl->pipelines[dispatch.pipelineIndex];

        // Vulkan records the update's bytes in the command buffer. Queue dependencies
        // keep the shared device-local buffer safe across dispatches and frames in flight.
        if (dispatch.constantBufferDataSize &&
            (!constants_written || !dispatch.constantBufferDataMatchesPreviousDispatch)) {
            Barrier(cmd, Stage::eComputeShader | Stage::eTransfer,
                    Access::eUniformRead | Access::eTransferWrite, Stage::eTransfer,
                    Access::eTransferWrite);
            cmd.updateBuffer(impl->constants, 0, dispatch.constantBufferDataSize,
                             dispatch.constantBufferData);
            Barrier(cmd, Stage::eTransfer, Access::eTransferWrite, Stage::eComputeShader,
                    Access::eUniformRead);
            constants_written = true;
        }
        if (i) {
            Barrier(cmd, Stage::eComputeShader, ShaderAccess, Stage::eComputeShader, ShaderAccess);
        }
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline.layout, 0,
                               std::array{sets[i], impl->constants_set}, {});
        cmd.dispatch(dispatch.gridWidth, dispatch.gridHeight, 1);
    }
    return true;
}

vk::ImageView RtNrd::View(Resource type) const {
    const auto* image = impl->FindImage({.type = type});
    return impl->initialized && image ? image->view : vk::ImageView{};
}

const char* RtNrd::Error() const {
    return impl->error;
}

} // namespace Vulkan

#endif // BB_NRD
