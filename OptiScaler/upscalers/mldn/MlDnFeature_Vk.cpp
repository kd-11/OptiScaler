#include <pch.h>
#include "MlDnFeature_Vk.h"

#include <Config.h>
#include <State.h>
#include <misc/DeferredRelease.h>
#include <proxies/FfxApi_Proxy.h>
#include <fsr4/FSR4DriverProviderVk.h>
#include <proxies/NVNGX_Proxy.h>
#include <hooks/Vulkan_Hooks.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"

#include <nr_mldn_vulkan.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <vector>

// A retired DLSS feature is released this many frames after its last use, when the GPU is done with it
static constexpr uint32_t retireFrames = 8;

static constexpr VkImageSubresourceRange colorRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

// An image NGX hands over (Vulkan: NVSDK_NGX_Resource_VK), nullptr when absent or a buffer
static const NVSDK_NGX_Resource_VK* Image(const NVSDK_NGX_Parameter* p, const char* key)
{
    NVSDK_NGX_Resource_VK* resource = nullptr;

    if (p->Get(key, (void**) &resource) != NVSDK_NGX_Result_Success || resource == nullptr ||
        resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || resource->Resource.ImageViewInfo.Image == nullptr)
        return nullptr;

    return resource;
}

static void Barrier(VkCommandBuffer cmd, VkImage image, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                    VkImageLayout from, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess, VkImageLayout to,
                    const VkImageSubresourceRange& range)
{
    VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = range;
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The game's output image, written by a compute shader in between (the copy, or DLSS): earlier accesses done before,
// the writes visible to everything after
static void OutputBefore(VkCommandBuffer cmd, const NVSDK_NGX_ImageViewInfo_VK& out)
{
    Barrier(cmd, out.Image, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_IMAGE_LAYOUT_GENERAL, out.SubresourceRange);
}

static void OutputAfter(VkCommandBuffer cmd, const NVSDK_NGX_ImageViewInfo_VK& out)
{
    Barrier(cmd, out.Image, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_IMAGE_LAYOUT_GENERAL, out.SubresourceRange);
}

bool MlDnFeatureVk::DlssUpscalingAvailable(VkPhysicalDevice physicalDevice, std::string* reason)
{
    if (physicalDevice == VK_NULL_HANDLE)
        return DlssAvailable(nullptr, reason);

    VkPhysicalDeviceIDProperties id { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
    VkPhysicalDeviceProperties2 properties { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id };

    {
        ScopedSkipSpoofingGlobal skipSpoofing {};
        vkGetPhysicalDeviceProperties2(physicalDevice, &properties);
    }

    if (id.deviceLUIDValid != VK_TRUE)
    {
        if (reason != nullptr)
            *reason = "Not available on this GPU";

        return false;
    }

    LUID luid;
    std::memcpy(&luid, id.deviceLUID, sizeof(luid));
    return DlssAvailable(&luid, reason);
}

MlDnFeatureVk::MlDnFeatureVk(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters)
    : IFeature(InHandleId, InParameters), MlDnFeature(InHandleId, InParameters), IFeature_Vk(InHandleId, InParameters)
{
}

MlDnFeatureVk::~MlDnFeatureVk()
{
    if (!State::Instance().isShuttingDown)
    {
        RetireDlss();
        ReleaseRetired(true);
        ReleaseResultView();
    }
}

void MlDnFeatureVk::ReleaseResultView()
{
    if (_resultView != VK_NULL_HANDLE)
    {
        // Command buffers in flight can still reference it
        DeferredRelease::Enqueue([device = Device, view = _resultView]() { vkDestroyImageView(device, view, nullptr); },
                                 (uint64_t) Device);
    }

    _resultView = VK_NULL_HANDLE;
    _resultImage = VK_NULL_HANDLE;
}

VkImageView MlDnFeatureVk::ResultView(VkImage image)
{
    if (image == _resultImage && _resultView != VK_NULL_HANDLE)
        return _resultView;

    ReleaseResultView();

    VkImageViewCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    info.subresourceRange = colorRange;

    if (vkCreateImageView(Device, &info, nullptr, &_resultView) != VK_SUCCESS)
    {
        LOG_ERROR("[MLDN] can't create a view of the result");
        _resultView = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }

    _resultImage = image;
    return _resultView;
}

bool MlDnFeatureVk::CreateContext(const NVSDK_NGX_Parameter* params)
{
    // FSR goes through the same unhooked FidelityFX entry points as OptiScaler's own FSR, never the game's (hooked)
    // DLL: the FFX SDK's upscalers and the driver's FSR 4, each context with the one its version belongs to
    MlDnFfxEntryPoints ffx {};
    ffx.sType = MLDN_STYPE_FFX_ENTRY_POINTS;
    ffx.size = sizeof(ffx);
    const void* chain = nullptr;

    FfxApiProxy::InitFfxVk();
    const bool sdk = FfxApiProxy::IsSRReadyVk();
    const bool driver =
        FSR4DriverProviderVk::Init() &&
        FSR4DriverProviderVk::IsSupported(Device, PhysicalDevice, GDPA != nullptr ? GDPA : vkGetDeviceProcAddr);

    if (sdk || driver)
    {
        ffx.createContext = reinterpret_cast<void*>(static_cast<PfnFfxCreateContext>(&FfxApiProxy::VULKAN_CreateContext));
        ffx.destroyContext =
            reinterpret_cast<void*>(static_cast<PfnFfxDestroyContext>(&FfxApiProxy::VULKAN_DestroyContext));
        ffx.configure = reinterpret_cast<void*>(static_cast<PfnFfxConfigure>(&FfxApiProxy::VULKAN_Configure));
        ffx.query = reinterpret_cast<void*>(static_cast<PfnFfxQuery>(&FfxApiProxy::VULKAN_Query));
        ffx.dispatch = reinterpret_cast<void*>(static_cast<PfnFfxDispatch>(&FfxApiProxy::VULKAN_Dispatch));
        chain = &ffx;

        LOG_INFO("[MLDN] FidelityFX on Vulkan: FFX SDK {}, driver FSR {}", sdk ? "loaded" : "missing",
                 driver ? FSR4DriverProviderVk::VersionName() : "unavailable");
    }
    else
    {
        LOG_WARN("[MLDN] FidelityFX isn't loaded on Vulkan, MLDN upscales without FSR");
    }

    MlDnVkDevice dev {};
    dev.sType = MLDN_STYPE_VK_DEVICE;
    dev.size = sizeof(dev);
    dev.instance = Instance;
    dev.physicalDevice = PhysicalDevice;
    dev.device = Device;
    dev.apiVersion = VK_API_VERSION_1_3;
    dev.getInstanceProcAddr = GIPA != nullptr ? GIPA : vkGetInstanceProcAddr;

    // The extensions and features the device was created with: MLDN runs its matrix convolutions where it has them
    VulkanHooks::DeviceFeatures created;

    if (VulkanHooks::CreatedWith(Device, created))
    {
        _extensions = std::move(created.extensions);
        _extensionNames.clear();

        for (const auto& name : _extensions)
            _extensionNames.push_back(name.c_str());

        _coopFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
        _coopFeatures.cooperativeMatrix = created.cooperativeMatrix;
        _features13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &_coopFeatures };
        _features13.subgroupSizeControl = created.subgroupSizeControl;
        _features13.computeFullSubgroups = created.computeFullSubgroups;
        _features12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &_features13 };
        _features12.shaderFloat16 = created.shaderFloat16;
        _features12.vulkanMemoryModel = created.vulkanMemoryModel;
        _features12.vulkanMemoryModelDeviceScope = created.vulkanMemoryModelDeviceScope;
        _features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &_features12 };

        dev.enabledExtensionCount = (uint32_t) _extensionNames.size();
        dev.enabledExtensions = _extensionNames.data();
        dev.enabledFeatures = &_features;

        LOG_INFO("[MLDN] Vulkan device: cooperative matrix {}, memory model {} (device scope {}), FP16 {}, subgroup size "
                 "control {}",
                 created.cooperativeMatrix, created.vulkanMemoryModel, created.vulkanMemoryModelDeviceScope,
                 created.shaderFloat16, created.subgroupSizeControl && created.computeFullSubgroups);
    }
    else
    {
        LOG_WARN("[MLDN] the Vulkan device's creation wasn't seen: no matrix convolutions");
    }

    return MlDnFeature::CreateContext(&dev, chain, params);
}

bool MlDnFeatureVk::InitInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters)
{
    if (IsInited())
        return true;

    if (!SetInitParameters(InParameters))
    {
        LOG_ERROR("[MLDN] missing creation parameters");
        return false;
    }

    _dlssUsable = DlssUpscalingAvailable(PhysicalDevice, &_dlssWhy);

    _copy = std::make_unique<ResourceCopy_Vk>("MLDN output", Device, PhysicalDevice);

    if (!_copy->IsInit())
    {
        LOG_ERROR("[MLDN] the output copy can't run");
        return false;
    }

    if (!CreateContext(InParameters))
        return false;

    SetInit(true);
    return true;
}

// NGX's super resolution, created for this feature's sizes and the menu's preset
bool MlDnFeatureVk::EnsureDlss(VkCommandBuffer cmd)
{
    const uint32_t preset = Config::Instance()->MLDNDlssPreset.value_or_default();

    if (_dlss != nullptr && (preset != _dlssPreset || _dlssRender.width != _maxRender.width ||
                             _dlssRender.height != _maxRender.height))
        RetireDlss();

    if (_dlss != nullptr)
        return true;

    auto fail = [this](const char* why)
    {
        LOG_ERROR("[MLDN] DLSS can't upscale ({}), FSR upscales instead", why);
        _dlssFailed = true;
        return false;
    };

    if (NVNGXProxy::NVNGXModule() == nullptr)
        NVNGXProxy::InitNVNGX();

    if (NVNGXProxy::NVNGXModule() == nullptr)
        return fail("nvngx.dll not loaded");

    NVNGXProxy::InitVulkan(Instance, PhysicalDevice, Device, GIPA != nullptr ? GIPA : vkGetInstanceProcAddr,
                           GDPA != nullptr ? GDPA : vkGetDeviceProcAddr);

    if (!NVNGXProxy::IsVulkanInited())
        return fail("NGX did not initialise");

    if (NVNGXProxy::VULKAN_CreateFeature() == nullptr || NVNGXProxy::VULKAN_EvaluateFeature() == nullptr ||
        NVNGXProxy::VULKAN_ReleaseFeature() == nullptr)
        return fail("NGX entry points missing");

    // The game's RR creation (sizes, quality mode, flags) in an NGX-owned block, the preset for every quality mode
    NVSDK_NGX_Parameter* cp = nullptr;
    const bool allocated = NVNGXProxy::VULKAN_AllocateParameters() != nullptr;

    if (allocated)
        NVNGXProxy::VULKAN_AllocateParameters()(&cp);
    else if (NVNGXProxy::VULKAN_GetParameters() != nullptr)
        NVNGXProxy::VULKAN_GetParameters()(&cp);

    if (cp == nullptr)
        return fail("no NGX parameter block");

    cp->Set(NVSDK_NGX_Parameter_Width, _maxRender.width);
    cp->Set(NVSDK_NGX_Parameter_Height, _maxRender.height);
    cp->Set(NVSDK_NGX_Parameter_OutWidth, TargetWidth());
    cp->Set(NVSDK_NGX_Parameter_OutHeight, TargetHeight());
    cp->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) PerfQualityValue());
    cp->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, GetFeatureFlags());

    for (const char* key :
         { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance })
        cp->Set(key, preset);

    const NVSDK_NGX_Result result =
        NVNGXProxy::VULKAN_CreateFeature()(cmd, NVSDK_NGX_Feature_SuperSampling, cp, &_dlss);

    if (allocated && NVNGXProxy::VULKAN_DestroyParameters() != nullptr)
        NVNGXProxy::VULKAN_DestroyParameters()(cp);

    if (result != NVSDK_NGX_Result_Success || _dlss == nullptr)
    {
        _dlss = nullptr;
        LOG_ERROR("[MLDN] DLSS CreateFeature: {:X}", (unsigned int) result);
        return fail("CreateFeature failed");
    }

    _dlssPreset = preset;
    _dlssRender = _maxRender;
    _dlssReset = true;

    std::vector<std::string> dlls;

    if (!State::Instance().NGX_OTA_Dlss.empty())
        dlls.push_back(State::Instance().NGX_OTA_Dlss);

    dlls.push_back("nvngx_dlss.dll");

    const auto version = GetVersionUsingNGXSnippet(dlls);
    const std::string presetName = preset == 0                  ? "default preset"
                                   : preset == NV_PRESET_LATEST ? "latest preset"
                                                                : std::format("preset {}", char('A' + preset - 1));

    _dlssName = version > feature_version { 0, 0, 0 }
                    ? std::format("DLSS {}.{}.{} ({})", version.major, version.minor, version.patch, presetName)
                    : std::format("DLSS ({})", presetName);

    LOG_INFO("[MLDN] {} upscales the denoised image: {}x{} -> {}x{}", _dlssName, _maxRender.width, _maxRender.height,
             TargetWidth(), TargetHeight());

    return true;
}

void MlDnFeatureVk::RetireDlss()
{
    if (_dlss != nullptr)
        _retired.push_back({ _dlss, _frameIndex });

    _dlss = nullptr;
}

void MlDnFeatureVk::ReleaseRetired(bool all)
{
    std::erase_if(_retired,
                  [&](const Retired& retired)
                  {
                      if (!all && _frameIndex - retired.frame < retireFrames)
                          return false;

                      if (NVNGXProxy::VULKAN_ReleaseFeature() != nullptr)
                          NVNGXProxy::VULKAN_ReleaseFeature()(retired.handle);

                      return true;
                  });
}

// DLSS when wanted and it can run, else retired (its memory goes once the GPU is done with it)
bool MlDnFeatureVk::PrepareDlss(void* commandList)
{
    bool dlss = WantDlss();

    if (dlss && !EnsureDlss(static_cast<VkCommandBuffer>(commandList)))
        dlss = false;

    if (!dlss)
        RetireDlss();

    ReleaseRetired(false);
    return dlss;
}

// DLSS on the denoised image: the game's parameters with its colour swapped for ours (subrect at the origin), the rest
// (depth, motion, jitter, exposure, output) as the game gave them to Ray Reconstruction. NGX reads its inputs in
// SHADER_READ_ONLY_OPTIMAL and writes the output in GENERAL
bool MlDnFeatureVk::EvaluateDlss(VkCommandBuffer cmd, NVSDK_NGX_Parameter* params, const MlDnVkImage& denoised,
                                 MlDnExtent2D size)
{
    const NVSDK_NGX_Resource_VK* target = Image(params, NVSDK_NGX_Parameter_Output);
    const VkImageView view = ResultView(denoised.image);

    if (target == nullptr || view == VK_NULL_HANDLE)
        return false;

    void* color = nullptr;
    params->Get(NVSDK_NGX_Parameter_Color, &color);
    const auto baseX = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0.0f);
    const auto baseY = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0.0f);
    const auto reset = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_Reset, 0.0f);

    NVSDK_NGX_Resource_VK ours = NVSDK_NGX_Create_ImageView_Resource_VK(
        view, denoised.image, colorRange, VK_FORMAT_R16G16B16A16_SFLOAT, size.width, size.height, false);

    Barrier(cmd, denoised.image, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, denoised.layout,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            colorRange);
    OutputBefore(cmd, target->Resource.ImageViewInfo);

    params->Set(NVSDK_NGX_Parameter_Color, (void*) &ours);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);

    if (_dlssReset)
        params->Set(NVSDK_NGX_Parameter_Reset, 1u);

    const auto result = NVNGXProxy::VULKAN_EvaluateFeature()(cmd, _dlss, params, nullptr);

    params->Set(NVSDK_NGX_Parameter_Color, color);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, baseX);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, baseY);
    params->Set(NVSDK_NGX_Parameter_Reset, reset);

    OutputAfter(cmd, target->Resource.ImageViewInfo);
    Barrier(cmd, denoised.image, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            denoised.layout, colorRange);

    _dlssReset = false;

    if (result != NVSDK_NGX_Result_Success)
    {
        LOG_ERROR("[MLDN] DLSS EvaluateFeature: {:X}, FSR upscales from the next frame", (unsigned int) result);
        _dlssFailed = true;
        RetireDlss();
        return false;
    }

    return true;
}

// FSR sharpens inside the SDK. DLSS and the display stage have no sharpening of their own, RCAS runs after them
std::optional<float> MlDnFeatureVk::HostSharpness()
{
    if (_ran == MLDN_UPSCALER_FSR4 || _ran == MLDN_UPSCALER_FSR3)
        return 0.0f;

    return Config::Instance()->MLDNSharpness.value_or_default();
}

bool MlDnFeatureVk::EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters)
{
    const auto* sdk = MlDnSdk::Api();

    if (!IsInited() || _context == nullptr || sdk == nullptr || InCmdBuffer == VK_NULL_HANDLE || InParameters == nullptr)
        return false;

    unsigned int renderWidth = RenderWidth(), renderHeight = RenderHeight();
    GetRenderResolution(InParameters, &renderWidth, &renderHeight);

    // Bigger than at creation (dynamic resolution above the creation size): the context grows
    if (renderWidth > _maxRender.width || renderHeight > _maxRender.height)
    {
        LOG_INFO("[MLDN] render size {}x{} above the context's {}x{}, recreating", renderWidth, renderHeight,
                 _maxRender.width, _maxRender.height);

        _renderWidth = std::max(_renderWidth, renderWidth);
        _renderHeight = std::max(_renderHeight, renderHeight);

        if (!CreateContext(InParameters))
            return false;
    }

    ApplySettings(InCmdBuffer);

    const NVSDK_NGX_Resource_VK* target = Image(InParameters, NVSDK_NGX_Parameter_Output);

    if (target == nullptr || target->Resource.ImageViewInfo.ImageView == VK_NULL_HANDLE)
    {
        LOG_ERROR("[MLDN] no output image");
        return false;
    }

    // The inputs as NGX hands them on Vulkan: shader-readable, written before by any stage
    const auto keys = InputKeys();
    std::vector<MlDnVkImage> images(keys.size());
    std::vector<MlDnFrameInput> inputs(keys.size());
    uint32_t inputCount = 0;

    for (const auto& key : keys)
    {
        // the first entry the frame takes for each input
        if (!UseInput(key, InParameters) ||
            std::any_of(inputs.begin(), inputs.begin() + inputCount, [&](const MlDnFrameInput& in) { return in.input == key.input; }))
            continue;

        const auto* resource = Image(InParameters, key.resource);

        if (resource == nullptr)
            continue;

        const auto& view = resource->Resource.ImageViewInfo;
        auto& image = images[inputCount];
        image.sType = MLDN_STYPE_VK_IMAGE;
        image.size = sizeof(image);
        image.image = view.Image;
        image.format = view.Format;
        image.subresourceRange = view.SubresourceRange;
        image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        image.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        image.accessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        image.queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        image.extent = { view.Width, view.Height };

        auto& in = inputs[inputCount];
        in.sType = MLDN_STYPE_FRAME_INPUT;
        in.size = sizeof(in);
        in.input = key.input;
        in.x = (uint32_t) NumberOr(InParameters, key.baseX, 0.0f);
        in.y = (uint32_t) NumberOr(InParameters, key.baseY, 0.0f);
        in.resource = &image;
        inputCount++;
    }

    MlDnVkCommandBuffer commandBuffer {};
    commandBuffer.sType = MLDN_STYPE_VK_COMMAND_BUFFER;
    commandBuffer.size = sizeof(commandBuffer);
    commandBuffer.commandBuffer = InCmdBuffer;

    MlDnFrameDesc frame {};
    DescribeFrame(InParameters, renderWidth, renderHeight, frame);
    frame.commandList = &commandBuffer;
    frame.inputCount = inputCount;
    frame.inputs = inputs.data();

    if (!_loggedInputs)
    {
        _loggedInputs = true;

        std::string present;

        for (uint32_t i = 0; i < inputCount; i++)
            present += std::format(" {}@({},{}) {}x{} format {}", InputName(inputs[i].input), inputs[i].x,
                                   inputs[i].y, images[i].extent.width, images[i].extent.height,
                                   (int) images[i].format);

        LOG_INFO("[MLDN] Vulkan inputs {}x{}:{} | MV scale {} {}, pre-exposure {}, view {}, proj {}", renderWidth,
                 renderHeight, present, frame.motionVectorScaleX, frame.motionVectorScaleY, frame.preExposure,
                 (frame.flags & MLDN_FRAME_FLAG_HAS_WORLD_TO_VIEW) != 0,
                 (frame.flags & MLDN_FRAME_FLAG_HAS_VIEW_TO_CLIP) != 0);
    }

    MlDnDispatchResult dispatched {};

    if (!Dispatch(frame, dispatched))
        return false;

    MlDnVkImage result {};
    std::memcpy(&result, dispatched.output,
                std::min<size_t>(sizeof(result), ((const MlDnStructHeader*) dispatched.output)->size));

    // The denoised render-resolution image: DLSS upscales it into the game's output itself
    if (dispatched.upscaler == MLDN_UPSCALER_NONE)
    {
        if (_dlss == nullptr || !EvaluateDlss(InCmdBuffer, InParameters, result, dispatched.outputSize))
            return false;

        _frameCount++;
        return true;
    }

    if (dispatched.outputSize.width != TargetWidth() || dispatched.outputSize.height != TargetHeight())
    {
        LOG_ERROR("[MLDN] output {}x{} instead of {}x{}", dispatched.outputSize.width, dispatched.outputSize.height,
                  TargetWidth(), TargetHeight());
        return false;
    }

    const VkImageView resultView = ResultView(result.image);

    if (resultView == VK_NULL_HANDLE)
        return false;

    // The SDK's RGBA16F result -> the output in its own format. The output stays in GENERAL as NGX has it; the SDK
    // gets its image back in the layout it named
    const auto& out = target->Resource.ImageViewInfo;

    Barrier(InCmdBuffer, result.image, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, result.layout,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            colorRange);
    OutputBefore(InCmdBuffer, out);

    const bool copied = _copy->Dispatch(Device, InCmdBuffer, resultView, out.ImageView, { TargetWidth(), TargetHeight() });

    OutputAfter(InCmdBuffer, out);
    Barrier(InCmdBuffer, result.image, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, result.layout,
            colorRange);

    if (!copied)
    {
        LOG_ERROR("[MLDN] output copy failed (format {})", (int) out.Format);
        return false;
    }

    _frameCount++;
    return true;
}
