#include <pch.h>
#include "MlDnFeature_Dx12.h"

#include <Config.h>
#include <State.h>
#include <misc/IdentifyGpu.h>
#include <proxies/FfxApi_Proxy.h>
#include <proxies/NVNGX_Proxy.h>

#include <cstring>
#include <format>
#include <vector>

static constexpr D3D12_RESOURCE_STATES srvState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// A retired DLSS feature is released this many frames after its last use, when the GPU is done with it
static constexpr uint32_t retireFrames = 8;

static ID3D12Resource* Resource(const NVSDK_NGX_Parameter* p, const char* key)
{
    ID3D12Resource* resource = nullptr;

    if (p->Get(key, &resource) != NVSDK_NGX_Result_Success)
        p->Get(key, (void**) &resource);

    return resource;
}

// The state each input arrives in: the configured barrier where OptiScaler has one, else shader resource as NGX wants
static D3D12_RESOURCE_STATES InputState(uint32_t input)
{
    const auto* config = Config::Instance();

    switch (input)
    {
    case MLDN_INPUT_COLOR:
        return (D3D12_RESOURCE_STATES) config->ColorResourceBarrier.value_or(srvState);

    case MLDN_INPUT_MOTION:
        return (D3D12_RESOURCE_STATES) config->MVResourceBarrier.value_or(srvState);

    case MLDN_INPUT_DEPTH:
        return (D3D12_RESOURCE_STATES) config->DepthResourceBarrier.value_or(srvState);

    default:
        return srvState;
    }
}

bool MlDnFeatureDx12::DlssUpscalingAvailable(ID3D12Device* device, std::string* reason)
{
    if (device == nullptr)
        return DlssAvailable(nullptr, reason);

    const LUID luid = device->GetAdapterLuid();
    return DlssAvailable(&luid, reason);
}

MlDnFeatureDx12::MlDnFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters)
    : IFeature(InHandleId, InParameters), MlDnFeature(InHandleId, InParameters), IFeature_Dx12(InHandleId, InParameters)
{
}

MlDnFeatureDx12::~MlDnFeatureDx12()
{
    if (!State::Instance().isShuttingDown)
    {
        RetireDlss();
        ReleaseRetired(true);
    }
}

bool MlDnFeatureDx12::CreateContext(ID3D12Device* device, const NVSDK_NGX_Parameter* params)
{
    // FSR goes through the same unhooked FidelityFX entry points as OptiScaler's own FSR, never the game's (hooked) DLL
    MlDnFfxEntryPoints ffx {};
    ffx.sType = MLDN_STYPE_FFX_ENTRY_POINTS;
    ffx.size = sizeof(ffx);
    const void* chain = nullptr;

    if (FfxApiProxy::InitFfxDx12() && FfxApiProxy::IsSRReady(false))
    {
        ffx.createContext = reinterpret_cast<void*>(static_cast<PfnFfxCreateContext>(&FfxApiProxy::D3D12_CreateContext));
        ffx.destroyContext =
            reinterpret_cast<void*>(static_cast<PfnFfxDestroyContext>(&FfxApiProxy::D3D12_DestroyContext));
        ffx.configure = reinterpret_cast<void*>(static_cast<PfnFfxConfigure>(&FfxApiProxy::D3D12_Configure));
        ffx.query = reinterpret_cast<void*>(static_cast<PfnFfxQuery>(&FfxApiProxy::D3D12_Query));
        ffx.dispatch = reinterpret_cast<void*>(static_cast<PfnFfxDispatch>(&FfxApiProxy::D3D12_Dispatch));
        chain = &ffx;
    }
    else
    {
        LOG_WARN("[MLDN] FidelityFX isn't loaded, MLDN upscales without FSR");
    }

    MlDnD3D12Device dev {};
    dev.sType = MLDN_STYPE_D3D12_DEVICE;
    dev.size = sizeof(dev);
    dev.device = device;

    return MlDnFeature::CreateContext(&dev, chain, params);
}

bool MlDnFeatureDx12::InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    if (IsInited())
        return true;

    if (!SetInitParameters(InParameters))
    {
        LOG_ERROR("[MLDN] missing creation parameters");
        return false;
    }

    _dlssUsable = DlssUpscalingAvailable(Device, &_dlssWhy);

    if (!CreateContext(Device, InParameters))
        return false;

    SetInit(true);
    return true;
}

// NGX's super resolution, created for this feature's sizes and the menu's preset
bool MlDnFeatureDx12::EnsureDlss(ID3D12GraphicsCommandList* list)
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

    if (NVNGXProxy::NVNGXModule() == nullptr || !NVNGXProxy::InitDx12(Device))
        return fail("NGX did not initialise");

    if (NVNGXProxy::D3D12_CreateFeature() == nullptr || NVNGXProxy::D3D12_EvaluateFeature() == nullptr ||
        NVNGXProxy::D3D12_ReleaseFeature() == nullptr)
        return fail("NGX entry points missing");

    // The game's RR creation (sizes, quality mode, flags) in an NGX-owned block, the preset for every quality mode
    NVSDK_NGX_Parameter* cp = nullptr;
    const bool allocated = NVNGXProxy::D3D12_AllocateParameters() != nullptr;

    if (allocated)
        NVNGXProxy::D3D12_AllocateParameters()(&cp);
    else if (NVNGXProxy::D3D12_GetParameters() != nullptr)
        NVNGXProxy::D3D12_GetParameters()(&cp);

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

    NVSDK_NGX_Result result;

    {
        ScopedSkipHeapCapture skipHeapCapture {};
        result = NVNGXProxy::D3D12_CreateFeature()(list, NVSDK_NGX_Feature_SuperSampling, cp, &_dlss);
    }

    if (allocated && NVNGXProxy::D3D12_DestroyParameters() != nullptr)
        NVNGXProxy::D3D12_DestroyParameters()(cp);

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

void MlDnFeatureDx12::RetireDlss()
{
    if (_dlss != nullptr)
        _retired.push_back({ _dlss, _frameIndex });

    _dlss = nullptr;
}

void MlDnFeatureDx12::ReleaseRetired(bool all)
{
    std::erase_if(_retired,
                  [&](const Retired& retired)
                  {
                      if (!all && _frameIndex - retired.frame < retireFrames)
                          return false;

                      if (NVNGXProxy::D3D12_ReleaseFeature() != nullptr)
                          NVNGXProxy::D3D12_ReleaseFeature()(retired.handle);

                      return true;
                  });
}

// DLSS when wanted and it can run, else retired (its memory goes once the GPU is done with it)
bool MlDnFeatureDx12::PrepareDlss(void* commandList)
{
    bool dlss = WantDlss();

    if (dlss && !EnsureDlss(static_cast<ID3D12GraphicsCommandList*>(commandList)))
        dlss = false;

    if (!dlss)
        RetireDlss();

    ReleaseRetired(false);
    return dlss;
}

// DLSS on the denoised image: the game's parameters with its colour swapped for ours (subrect at the origin), the rest
// (depth, motion, jitter, exposure, output) as the game gave them to Ray Reconstruction
bool MlDnFeatureDx12::EvaluateDlss(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params,
                                   const MlDnD3D12Resource& denoised)
{
    ID3D12Resource* color = Resource(params, NVSDK_NGX_Parameter_Color);
    const auto baseX = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0.0f);
    const auto baseY = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0.0f);
    const auto reset = (unsigned int) NumberOr(params, NVSDK_NGX_Parameter_Reset, 0.0f);

    const bool readable = (denoised.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0;

    if (!readable)
        ResourceBarrier(list, denoised.resource, denoised.state, srvState);

    params->Set(NVSDK_NGX_Parameter_Color, denoised.resource);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);

    if (_dlssReset)
        params->Set(NVSDK_NGX_Parameter_Reset, 1u);

    const auto result = NVNGXProxy::D3D12_EvaluateFeature()(list, _dlss, params, nullptr);

    params->Set(NVSDK_NGX_Parameter_Color, color);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, baseX);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, baseY);
    params->Set(NVSDK_NGX_Parameter_Reset, reset);

    if (!readable)
        ResourceBarrier(list, denoised.resource, srvState, denoised.state);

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

#ifdef MLDN_CAPTURE
// A captured frame (capture builds): the model, what upscaled it, and every setting the context holds (sdk.*
// included), so a replay through the SDK can run it the same way
void MlDnFeatureDx12::CaptureOutputInfo(MlDnCapture::OutputInfo& info)
{
    {
        std::scoped_lock lock(_statusMutex);
        info.model = _status.model;
    }

    info.build = _build;
    info.upscaler = _ranName;

    const auto* sdk = MlDnSdk::Api();
    std::vector<MlDnSettingInfo> settings;
    uint32_t count = 0;

    if (sdk == nullptr || sdk->EnumerateSettings(_context, &count, nullptr) < MLDN_SUCCESS || count == 0)
        return;

    settings.resize(count);

    for (auto& setting : settings)
    {
        setting.sType = MLDN_STYPE_SETTING_INFO;
        setting.size = sizeof(setting);
    }

    if (sdk->EnumerateSettings(_context, &count, settings.data()) < MLDN_SUCCESS)
        return;

    for (uint32_t i = 0; i < count; i++)
    {
        if (settings[i].key != nullptr)
            info.settings.emplace_back(settings[i].key, settings[i].value);
    }
}
#endif

// FSR sharpens inside the SDK. DLSS and the display stage have no sharpening of their own, RCAS runs after them
std::optional<float> MlDnFeatureDx12::HostSharpness()
{
    if (_ran == MLDN_UPSCALER_FSR4 || _ran == MLDN_UPSCALER_FSR3)
        return 0.0f;

    return Config::Instance()->MLDNSharpness.value_or_default();
}

bool MlDnFeatureDx12::EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    const auto* sdk = MlDnSdk::Api();

    if (!IsInited() || _context == nullptr || sdk == nullptr || InCommandList == nullptr || InParameters == nullptr)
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

        if (!CreateContext(Device, InParameters))
            return false;
    }

    ApplySettings(InCommandList);

    ID3D12Resource* target = Resource(InParameters, NVSDK_NGX_Parameter_Output);

    if (target == nullptr)
    {
        LOG_ERROR("[MLDN] no output resource");
        return false;
    }

    const auto keys = InputKeys();
    std::vector<MlDnD3D12Resource> resources(keys.size());
    std::vector<MlDnFrameInput> inputs(keys.size());
    uint32_t inputCount = 0;

    for (const auto& key : keys)
    {
        auto* resource = Resource(InParameters, key.resource);

        if (resource == nullptr)
            continue;

        auto& r = resources[inputCount];
        r.sType = MLDN_STYPE_D3D12_RESOURCE;
        r.size = sizeof(r);
        r.resource = resource;
        r.state = InputState(key.input);

        auto& in = inputs[inputCount];
        in.sType = MLDN_STYPE_FRAME_INPUT;
        in.size = sizeof(in);
        in.input = key.input;
        in.x = (uint32_t) NumberOr(InParameters, key.baseX, 0.0f);
        in.y = (uint32_t) NumberOr(InParameters, key.baseY, 0.0f);
        in.resource = &r;
        inputCount++;
    }

    MlDnD3D12CommandList list {};
    list.sType = MLDN_STYPE_D3D12_COMMAND_LIST;
    list.size = sizeof(list);
    list.commandList = InCommandList;

    MlDnFrameDesc frame {};
    DescribeFrame(InParameters, renderWidth, renderHeight, frame);
    frame.commandList = &list;
    frame.inputCount = inputCount;
    frame.inputs = inputs.data();

    if (!_loggedInputs)
    {
        _loggedInputs = true;

        std::string present;

        for (uint32_t i = 0; i < inputCount; i++)
        {
            const auto desc = resources[i].resource->GetDesc();
            present += std::format(" {}@({},{}) format {}", InputName(inputs[i].input), inputs[i].x, inputs[i].y,
                                   (int) desc.Format);
        }

        LOG_INFO("[MLDN] inputs {}x{}:{} | MV scale {} {}, pre-exposure {}, view {}, proj {}", renderWidth,
                 renderHeight, present, frame.motionVectorScaleX, frame.motionVectorScaleY, frame.preExposure,
                 (frame.flags & MLDN_FRAME_FLAG_HAS_WORLD_TO_VIEW) != 0,
                 (frame.flags & MLDN_FRAME_FLAG_HAS_VIEW_TO_CLIP) != 0);
    }

    MlDnDispatchResult dispatched {};

    if (!Dispatch(frame, dispatched))
        return false;

    MlDnD3D12Resource result {};
    std::memcpy(&result, dispatched.output,
                std::min<size_t>(sizeof(result), ((const MlDnStructHeader*) dispatched.output)->size));

    // The denoised render-resolution image: DLSS upscales it into the game's output itself
    if (dispatched.upscaler == MLDN_UPSCALER_NONE)
    {
        if (_dlss == nullptr || !EvaluateDlss(InCommandList, InParameters, result))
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

    // RGBA16F -> the target in its own format, the target is a UAV as an upscaler finds it
    const DXGI_FORMAT format = target->GetDesc().Format;

    if (_copy == nullptr || _copyFormat != format)
    {
        _copy = std::make_unique<FT_Dx12>("MLDN output", Device, format);
        _copyFormat = format;
    }

    if (!_copy->IsInit())
    {
        LOG_ERROR("[MLDN] output copy can't run (format {})", (int) format);
        return false;
    }

    const bool resultReadable = (result.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0;

    if (!resultReadable)
        ResourceBarrier(InCommandList, result.resource, result.state, srvState);

    if (Config::Instance()->OutputResourceBarrier.has_value())
        ResourceBarrier(InCommandList, target, (D3D12_RESOURCE_STATES) Config::Instance()->OutputResourceBarrier.value(),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const bool copied = _copy->Dispatch(InCommandList, result.resource, target);

    if (Config::Instance()->OutputResourceBarrier.has_value())
        ResourceBarrier(InCommandList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        (D3D12_RESOURCE_STATES) Config::Instance()->OutputResourceBarrier.value());

    // The SDK expects its output back in the state it named
    if (!resultReadable)
        ResourceBarrier(InCommandList, result.resource, srvState, result.state);

    if (!copied)
    {
        LOG_ERROR("[MLDN] output copy failed (format {})", (int) format);
        return false;
    }

    _frameCount++;
    return true;
}
