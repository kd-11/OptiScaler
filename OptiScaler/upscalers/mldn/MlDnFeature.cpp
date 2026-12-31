#include <pch.h>
#include "MlDnFeature.h"

#include <Config.h>
#include <State.h>
#include <misc/IdentifyGpu.h>
#include <mldn/MlDnSettings.h>
#include <mldn/MlDnGameHooks.h>
#include <mldn/MlDnNgxKeys.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <string_view>
#include <vector>

bool MlDnFeature::DlssAvailable(const LUID* adapter, std::string* reason)
{
    bool capable = false;

    if (adapter == nullptr)
    {
        capable = IdentifyGpu::getPrimaryGpu().dlssCapable;
    }
    else
    {
        for (const auto& gpu : IdentifyGpu::getAllGpus())
        {
            if (IsEqualLUID(gpu.luid, *adapter))
                capable = gpu.dlssCapable;
        }
    }

    const char* why = nullptr;

    if (!capable)
        why = "Needs an NVIDIA RTX GPU";
    else if (!Config::Instance()->DLSSEnabled.value_or_default())
        why = "DLSS is turned off in OptiScaler";
    else if (!State::Instance().NVNGX_DLSS_Path.has_value())
        why = "nvngx_dlss.dll not found";

    if (why != nullptr && reason != nullptr)
        *reason = why;

    return why == nullptr;
}

// DLSSD parameters (nvsdk_ngx_defs_dlssd.h, not in this tree)
#define MLDN_NGX_DiffuseAlbedo "DLSS.Input.DiffuseAlbedo"
#define MLDN_NGX_SpecularAlbedo "DLSS.Input.SpecularAlbedo"
#define MLDN_NGX_DiffuseAlbedo_Base_X "DLSS.Input.DiffuseAlbedo.Subrect.Base.X"
#define MLDN_NGX_DiffuseAlbedo_Base_Y "DLSS.Input.DiffuseAlbedo.Subrect.Base.Y"
#define MLDN_NGX_SpecularAlbedo_Base_X "DLSS.Input.SpecularAlbedo.Subrect.Base.X"
#define MLDN_NGX_SpecularAlbedo_Base_Y "DLSS.Input.SpecularAlbedo.Subrect.Base.Y"
#define MLDN_NGX_Normals_Base_X "DLSS.Input.Normals.Subrect.Base.X"
#define MLDN_NGX_Normals_Base_Y "DLSS.Input.Normals.Subrect.Base.Y"
#define MLDN_NGX_Roughness_Base_X "DLSS.Input.Roughness.Subrect.Base.X"
#define MLDN_NGX_Roughness_Base_Y "DLSS.Input.Roughness.Subrect.Base.Y"
#define MLDN_NGX_Roughness_Mode "DLSS.Roughness.Mode"
#define MLDN_NGX_Use_HW_Depth "DLSS.Use.HW.Depth"
#define MLDN_NGX_WorldToView "WorldToViewMatrix"
#define MLDN_NGX_ViewToClip "ViewToClipMatrix"
#define MLDN_NGX_SpecularHitDistance "DLSSD.SpecularHitDistance"
#define MLDN_NGX_ReflectedAlbedo "DLSSD.ReflectedAlbedo"
#define MLDN_NGX_ColorBeforeTransparency "DLSSD.ColorBeforeTransparency"
#define MLDN_NGX_ColorBeforeParticles "DLSSD.ColorBeforeParticles"

static const MlDnFeature::InputKey inputKeys[] = {
#ifdef MLDN_CAPTURE
    // Capture builds: the game hooks' debug view, their snapshot in place of the colour (same size and subrect)
    { MLDN_INPUT_COLOR, MlDnHooks::kShowKey, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
#endif
    { MLDN_INPUT_COLOR, NVSDK_NGX_Parameter_Color, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    { MLDN_INPUT_DIFFUSE_ALBEDO, MLDN_NGX_DiffuseAlbedo, MLDN_NGX_DiffuseAlbedo_Base_X, MLDN_NGX_DiffuseAlbedo_Base_Y },
    { MLDN_INPUT_SPECULAR_ALBEDO, MLDN_NGX_SpecularAlbedo, MLDN_NGX_SpecularAlbedo_Base_X,
      MLDN_NGX_SpecularAlbedo_Base_Y },
    { MLDN_INPUT_NORMALS, NVSDK_NGX_Parameter_GBuffer_Normals, MLDN_NGX_Normals_Base_X, MLDN_NGX_Normals_Base_Y },
    { MLDN_INPUT_DEPTH, NVSDK_NGX_Parameter_Depth, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y },
    { MLDN_INPUT_MOTION, NVSDK_NGX_Parameter_MotionVectors, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X,
      NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y },
    { MLDN_INPUT_ROUGHNESS, NVSDK_NGX_Parameter_GBuffer_Roughness, MLDN_NGX_Roughness_Base_X,
      MLDN_NGX_Roughness_Base_Y },
    // NGX has no subrect for the hit distance, it sits where the color does
    { MLDN_INPUT_SPECULAR_HIT_DISTANCE, MLDN_NGX_SpecularHitDistance,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    { MLDN_INPUT_REFLECTED_ALBEDO, MLDN_NGX_ReflectedAlbedo, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    // The noise-free guide, OR'd into MLDN's noise-free mask whenever the game sends it
    { MLDN_INPUT_COLOR_BIAS_MASK, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
      NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
      NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y },
    // Transparency, in either form. A layer blended over the result: DLSS's transparency layer (its single-texture form;
    // with a separate opacity texture it is left out), or the particle layer a game sends under ColorBeforeParticles
    // (GameQuirk::ParticleLayerOverlay). Else the colour as it was before the transparent passes: MLDN denoises it and
    // puts back what those passes changed. Neither colour-before buffer has a subrect of its own, they sit where the color
    // does. The other colour-before buffers are left out: games don't agree on what they hold
    { MLDN_INPUT_TRANSPARENCY_LAYER, NVSDK_NGX_Parameter_DLSS_TransparencyLayer,
      NVSDK_NGX_Parameter_DLSS_TransparencyLayer_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_TransparencyLayer_Subrect_Base_Y },
    { MLDN_INPUT_TRANSPARENCY_LAYER, MLDN_NGX_ColorBeforeParticles, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    { MLDN_INPUT_COLOR_BEFORE_TRANSPARENCY, MLDN_NGX_ColorBeforeTransparency,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    // The game hooks' copy of the colour before the transparent passes (mldn/MlDnGameHooks), for a game that sends no
    // transparency guide: the same texture as the colour, the same subrect
    { MLDN_INPUT_COLOR_BEFORE_TRANSPARENCY, MlDnHooks::kSnapshotKey, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    // The subsurface-scattering guide: where it marks skin, MLDN steadies the skin's colour (the model's "Steady skin
    // colour" setting)
    { MLDN_INPUT_SSS_GUIDE, NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide,
      NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide_Subrect_Base_X,
      NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide_Subrect_Base_Y },
};

std::span<const MlDnFeature::InputKey> MlDnFeature::InputKeys() { return inputKeys; }

static bool HasResource(const NVSDK_NGX_Parameter* p, const char* key)
{
    void* resource = nullptr;
    return p->Get(key, &resource) == NVSDK_NGX_Result_Success && resource != nullptr;
}

bool MlDnFeature::UseInput(const InputKey& key, const NVSDK_NGX_Parameter* p)
{
    if (key.resource == std::string_view(NVSDK_NGX_Parameter_DLSS_TransparencyLayer))
        return !HasResource(p, NVSDK_NGX_Parameter_DLSS_TransparencyLayerOpacity);

    if (key.resource == std::string_view(MLDN_NGX_ColorBeforeParticles))
        return State::Instance().gameQuirks[GameQuirk::ParticleLayerOverlay];

    // the game hooks' guide only stands in for one the game doesn't send (a layer of its own goes over the result)
    if (key.resource == std::string_view(MlDnHooks::kSnapshotKey))
        return !(HasResource(p, NVSDK_NGX_Parameter_DLSS_TransparencyLayer) &&
                 !HasResource(p, NVSDK_NGX_Parameter_DLSS_TransparencyLayerOpacity)) &&
               !(State::Instance().gameQuirks[GameQuirk::ParticleLayerOverlay] &&
                 HasResource(p, MLDN_NGX_ColorBeforeParticles));

    return true;
}

#ifdef MLDN_CAPTURE
void MlDnFeature::FillCaptureInfo(MlDnCapture::OutputInfo& info)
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

// Float first: OptiScaler's own table converts any stored number to the type asked for, asking for an integer first
// would truncate floats (jitter, MV scale)
bool MlDnFeature::Number(const NVSDK_NGX_Parameter* p, const char* key, float& out)
{
    if (float f = 0; p->Get(key, &f) == NVSDK_NGX_Result_Success)
    {
        out = f;
        return true;
    }

    if (double d = 0; p->Get(key, &d) == NVSDK_NGX_Result_Success)
    {
        out = (float) d;
        return true;
    }

    if (int i = 0; p->Get(key, &i) == NVSDK_NGX_Result_Success)
    {
        out = (float) i;
        return true;
    }

    if (unsigned int u = 0; p->Get(key, &u) == NVSDK_NGX_Result_Success)
    {
        out = (float) u;
        return true;
    }

    return false;
}

float MlDnFeature::NumberOr(const NVSDK_NGX_Parameter* p, const char* key, float fallback)
{
    float value = fallback;
    return Number(p, key, value) ? value : fallback;
}

static bool Matrix(const NVSDK_NGX_Parameter* p, const char* key, float out[16])
{
    void* m = nullptr;

    if (p->Get(key, &m) != NVSDK_NGX_Result_Success || m == nullptr)
        return false;

    std::memcpy(out, m, 16 * sizeof(float));
    return true;
}

const char* MlDnFeature::InputName(uint32_t input)
{
    switch (input)
    {
    case MLDN_INPUT_COLOR:
        return "colour";
    case MLDN_INPUT_DIFFUSE_ALBEDO:
        return "diffuse albedo";
    case MLDN_INPUT_SPECULAR_ALBEDO:
        return "specular albedo";
    case MLDN_INPUT_NORMALS:
        return "normals";
    case MLDN_INPUT_ROUGHNESS:
        return "roughness";
    case MLDN_INPUT_DEPTH:
        return "depth";
    case MLDN_INPUT_MOTION:
        return "motion";
    case MLDN_INPUT_SPECULAR_HIT_DISTANCE:
        return "specular hit distance";
    case MLDN_INPUT_MATERIAL_FLAGS:
        return "material flags";
    case MLDN_INPUT_MATERIAL_ID:
        return "material id";
    case MLDN_INPUT_SPECULAR_MOTION:
        return "specular motion";
    case MLDN_INPUT_DISOCCLUSION:
        return "disocclusion";
    case MLDN_INPUT_DIFFUSE_HIT_DISTANCE:
        return "diffuse hit distance";
    case MLDN_INPUT_REFLECTED_ALBEDO:
        return "reflected albedo";
    case MLDN_INPUT_COLOR_BIAS_MASK:
        return "colour bias mask";
    case MLDN_INPUT_TRANSPARENCY_LAYER:
        return "transparency layer";
    case MLDN_INPUT_COLOR_BEFORE_TRANSPARENCY:
        return "colour before transparency";
    case MLDN_INPUT_SSS_GUIDE:
        return "subsurface scattering guide";
    case MLDN_INPUT_TRANSPARENCY_HINT:
        return "transparency hint";
    case MLDN_INPUT_TRANSPARENCY_COMPOSITION_MASK:
        return "transparency composition mask";
    case MLDN_INPUT_SHADOW_HINT:
        return "shadow hint";
    case MLDN_INPUT_REFLECTION_HINT:
        return "reflection hint";
    case MLDN_INPUT_RESPONSIVITY_MASK:
        return "responsivity mask";
    default:
        return "?";
    }
}

static const char* StatusName(uint32_t status)
{
    static const char* names[] = { "used", "derived", "combined", "ignored", "absent", "missing" };
    return status < std::size(names) ? names[status] : "?";
}

// The SDK hint for the menu's upscaler. dlss: NGX upscales, the SDK returns the render-resolution image
static uint32_t HintFor(RRUpscaler asked, bool dlss)
{
    if (dlss)
        return MLDN_UPSCALER_NONE;

    switch (asked)
    {
    case RRUpscaler::FSR4:
        return MLDN_UPSCALER_FSR4;

    case RRUpscaler::FSR3:
        return MLDN_UPSCALER_FSR3;

    case RRUpscaler::Display:
        return MLDN_UPSCALER_MLDN_DISPLAY;

    default:
        return MLDN_UPSCALER_AUTO;
    }
}

// The model a [MLDN] Model code names: auto = the SDK's default (the newest stable model), auto-performance /
// auto-quality = the SDK's automatic choice with that preference, else a version. why says why it can't run on this
// device
static bool ModelFor(const std::string& code, ID3D12Device* device, MlDnModelSelector& selector, std::string& why)
{
    selector = {};

    if (code.empty() || code == MlDnSdk::kModelAuto)
        return true;

    if (code == MlDnSdk::kModelAutoPerformance || code == MlDnSdk::kModelAutoQuality)
    {
        selector.version = code == MlDnSdk::kModelAutoPerformance ? MLDN_MODEL_AUTO_PREFER_PERFORMANCE
                                                                  : MLDN_MODEL_AUTO_PREFER_QUALITY;
        return true;
    }

    for (const auto& model : MlDnSdk::Models(device))
    {
        if (MlDnSdk::VersionString(model.id.version) != code)
            continue;

        if (model.verdict != MLDN_VERDICT_COMPATIBLE)
        {
            why = model.verdictReason.empty() ? "not compatible" : model.verdictReason;
            return false;
        }

        selector = model.id;
        return true;
    }

    why = "not in this nr_mldn.dll";
    return false;
}

MlDnFeature::MlDnFeature(unsigned int handleId, NVSDK_NGX_Parameter* parameters) : IFeature(handleId, parameters)
{
    // Without nr_mldn.dll the provider falls back right away
    _moduleLoaded = MlDnSdk::Load();
}

MlDnFeature::~MlDnFeature() { DestroyContext(); }

void MlDnFeature::DestroyContext()
{
    if (_context != nullptr && MlDnSdk::Api() != nullptr && !State::Instance().isShuttingDown)
        MlDnSdk::Api()->DestroyContext(_context);

    _context = nullptr;
}

MlDnFeature::Status MlDnFeature::GetStatus() const
{
    std::scoped_lock lock(_statusMutex);
    return _status;
}

bool MlDnFeature::WantDlss() const
{
    const auto asked = Config::Instance()->MLDNUpscaler.value_or_default();
    return _dlssUsable && !_dlssFailed && (asked == RRUpscaler::DLSS || asked == RRUpscaler::Auto);
}

// The model, its derived inputs and the upscaler it starts with
void MlDnFeature::ReadNegotiation(const MlDnNegotiation& negotiation)
{
    const auto version = negotiation.model.version;
    _version = feature_version { MLDN_VERSION_MAJOR(version), MLDN_VERSION_MINOR(version), MLDN_VERSION_PATCH(version) };

    std::string name = std::format("MLDN v{} {}", negotiation.model.family, MlDnSdk::VersionString(version));
    bool displayStage = false;

    for (const auto& model : MlDnSdk::Models(ModelDevice()))
    {
        if (model.id.family == negotiation.model.family && model.id.version == version)
        {
            name = model.name;
            _build = model.build;
            displayStage = (model.capabilities & MLDN_MODEL_CAP_DISPLAY_STAGE) != 0;
            break;
        }
    }

    std::string derived;

    for (uint32_t i = 0; i < negotiation.inputCount; i++)
    {
        if (negotiation.inputs[i].status != MLDN_INPUT_STATUS_DERIVED)
            continue;

        derived += derived.empty() ? "" : ", ";
        derived += InputName(negotiation.inputs[i].input);
    }

    _ran = negotiation.upscaler;
    _ranName = negotiation.upscalerName != nullptr ? negotiation.upscalerName : "";

    std::scoped_lock lock(_statusMutex);
    _status.model = name;
    _status.derived = derived;
    _status.displayStage = displayStage;
}

// The running model's tunables as the SDK lists them: the family keys (the sdk.* keys have fixed controls)
void MlDnFeature::ReadTunables()
{
    const auto* sdk = MlDnSdk::Api();
    std::vector<MlDnSettingInfo> infos;
    uint32_t count = 0;

    if (sdk->EnumerateSettings(_context, &count, nullptr) >= MLDN_SUCCESS && count > 0)
    {
        infos.resize(count);

        for (auto& info : infos)
        {
            info.sType = MLDN_STYPE_SETTING_INFO;
            info.size = sizeof(info);
        }

        if (sdk->EnumerateSettings(_context, &count, infos.data()) < MLDN_SUCCESS)
            count = 0;
    }

    _tunables.clear();

    for (uint32_t i = 0; i < count; i++)
    {
        const auto& info = infos[i];

        // A type this build doesn't know (a newer contract) has no control
        if (info.key == nullptr || std::strncmp(info.key, "sdk.", 4) == 0 || info.type > MLDN_SETTING_TYPE_ENUM)
            continue;

        Setting setting;
        setting.key = info.key;
        setting.label = info.label != nullptr && info.label[0] != 0 ? info.label : info.key;
        setting.description = info.description != nullptr ? info.description : "";
        setting.unit = info.unit != nullptr ? info.unit : "";
        setting.type = info.type;
        setting.category = info.category;
        setting.flags = info.flags;
        setting.minValue = info.minValue;
        setting.maxValue = info.maxValue;
        setting.defaultValue = info.defaultValue;

        // A per-game default: the menu and "Reset to defaults" go by it too, a saved value still wins
        if (setting.key == "v10.edges.calm" && State::Instance().gameQuirks[GameQuirk::CalmThinEdges])
            setting.defaultValue = 1.0;

        setting.value = info.value;

        for (uint32_t e = 0; e < info.enumCount && info.enumNames != nullptr && info.enumValues != nullptr; e++)
        {
            setting.enumNames.push_back(info.enumNames[e] != nullptr ? info.enumNames[e] : "?");
            setting.enumValues.push_back(info.enumValues[e]);
        }

        _tunables.push_back(std::move(setting));
    }

    std::scoped_lock lock(_statusMutex);
    _status.tunables = _tunables;
}

// [MLDN.Settings] onto the keys the model exposes: the saved value, else the key's default. After a model change
// every key (the new version's defaults just loaded), otherwise only when a saved value changed
void MlDnFeature::ApplyTunables(bool modelChanged)
{
    const uint64_t revision = MlDnSettings::Revision();

    if (!modelChanged && revision == _tunablesRevision)
        return;

    _tunablesRevision = revision;

    const auto* sdk = MlDnSdk::Api();
    const auto saved = MlDnSettings::All();

    if (modelChanged)
        ReadTunables();

    bool changed = false;

    for (const auto& setting : _tunables)
    {
        double wanted = setting.defaultValue;

        if (const auto it = saved.find(setting.key); it != saved.end())
        {
            wanted = it->second;

            if (setting.type != MLDN_SETTING_TYPE_FLOAT)
                wanted = std::round(wanted);

            if (setting.type == MLDN_SETTING_TYPE_BOOL)
                wanted = wanted != 0.0 ? 1.0 : 0.0;
            else if (setting.type == MLDN_SETTING_TYPE_ENUM)
                wanted = std::ranges::find(setting.enumValues, (int32_t) wanted) != setting.enumValues.end()
                             ? wanted
                             : setting.defaultValue;
            else if (setting.maxValue > setting.minValue)
                wanted = std::clamp(wanted, setting.minValue, setting.maxValue);
        }

        if (wanted == setting.value)
            continue;

        if (const auto result = sdk->SetSetting(_context, setting.key.c_str(), wanted); result < MLDN_SUCCESS)
        {
            LOG_WARN("[MLDN] {} = {}: {} ({})", setting.key, wanted, sdk->GetLastError(), (int) result);
        }
        else
        {
            LOG_INFO("[MLDN] {} = {}", setting.key, wanted);
            changed = true;
        }
    }

    // Saved values the model doesn't expose stay saved for the versions that do
    if (modelChanged)
    {
        for (const auto& [key, value] : saved)
        {
            if (std::ranges::none_of(_tunables, [&](const Setting& setting) { return setting.key == key; }))
                LOG_INFO("[MLDN] saved {} = {} not applied: not a tunable of v{}.{}.{}", key, value, _version.major,
                         _version.minor, _version.patch);
        }
    }

    if (changed)
        ReadTunables();
}

bool MlDnFeature::CreateContext(const void* device, const void* chain, const NVSDK_NGX_Parameter* params)
{
    const auto* sdk = MlDnSdk::Api();

    if (sdk == nullptr)
        return false;

    DestroyContext();

    // Conventions are creation parameters of DLSSD, they stay in the game's table
    MlDnConventions conventions {};
    conventions.sType = MLDN_STYPE_CONVENTIONS;
    conventions.size = sizeof(conventions);
    conventions.pNext = chain;
    conventions.depthType = NumberOr(params, MLDN_NGX_Use_HW_Depth, 1.0f) != 0.0f ? MLDN_DEPTH_HARDWARE
                                                                                  : MLDN_DEPTH_LINEAR_VIEW_Z;
    conventions.roughnessSource = NumberOr(params, MLDN_NGX_Roughness_Mode, 0.0f) == 1.0f
                                      ? MLDN_ROUGHNESS_SOURCE_NORMALS_W
                                      : MLDN_ROUGHNESS_SOURCE_TEXTURE;

    // The depth direction as OptiScaler reads it for every upscaler: the game's DepthInverted creation flag, or the
    // user's [Depth] DepthInverted override. The SDK hands it to FSR as given
    conventions.depthDirection = DepthInverted() ? MLDN_DEPTH_DIRECTION_REVERSED : MLDN_DEPTH_DIRECTION_STANDARD;

    std::vector<MlDnInputDesc> declared;

    for (const auto& key : inputKeys)
    {
        MlDnInputDesc desc {};
        desc.sType = MLDN_STYPE_INPUT_DESC;
        desc.size = sizeof(desc);
        desc.input = key.input;
        declared.push_back(desc);
    }

    // The menu's model; one that can't run here leaves the default model running, with a note
    const std::string code = Config::Instance()->MLDNModel.value_or_default();
    MlDnModelSelector selector {};
    std::string why;

    if (ModelFor(code, ModelDevice(), selector, why))
    {
        _model = code;
        _failedModel.clear();
    }
    else
    {
        LOG_WARN("[MLDN] model {} can't run ({}), the default model runs", code, why);
        _model = "auto";
        _failedModel = code;
        _failedWhy = why;
    }

    _maxRender = { RenderWidth(), RenderHeight() };
    _hint = HintFor(Config::Instance()->MLDNUpscaler.value_or_default(), WantDlss());
    _sdkSharpness = -1.0f;

    MlDnContextCreateInfo info {};
    info.sType = MLDN_STYPE_CONTEXT_CREATE_INFO;
    info.size = sizeof(info);
    info.pNext = &conventions;
    info.device = device;
    info.model = selector;
    info.maxRenderSize = _maxRender;
    info.maxDisplaySize = { TargetWidth(), TargetHeight() };
    info.upscalerHint = _hint;
    info.inputCount = (uint32_t) declared.size();
    info.inputs = declared.data();

    MlDnNegotiation negotiation {};
    negotiation.sType = MLDN_STYPE_NEGOTIATION;
    negotiation.size = sizeof(negotiation);

    MlDnResult result;
    const MlDnInstance instance = MlDnSdk::Instance();

    {
        // The SDK picks its paths by the adapter's vendor, it has to see the real one
        ScopedSkipSpoofingThread skipSpoofing {};
        auto instanceLock = MlDnSdk::InstanceLock();
        result = sdk->CreateContext(instance, &info, &_context, &negotiation);
    }

    if (result < MLDN_SUCCESS || _context == nullptr)
    {
        LOG_ERROR("[MLDN] mldnCreateContext failed ({}): {}", (int) result, sdk->GetLastError());
        _context = nullptr;
        return false;
    }

    ReadNegotiation(negotiation);

    // What the hint resolved to; what runs is logged with the first frame (FSR 3.1 when FSR 4 isn't on the GPU)
    LOG_INFO("[MLDN] context: model v{} {}, render {}x{} -> {}x{}, upscaler asked {}, depth {} ({}), roughness {}",
             negotiation.model.family, MlDnSdk::VersionString(negotiation.model.version), RenderWidth(),
             RenderHeight(), TargetWidth(), TargetHeight(),
             _hint == MLDN_UPSCALER_NONE ? "none (DLSS upscales)"
                                         : (negotiation.upscalerName ? negotiation.upscalerName : "?"),
             conventions.depthType == MLDN_DEPTH_HARDWARE ? "hardware" : "linear",
             conventions.depthDirection == MLDN_DEPTH_DIRECTION_REVERSED ? "reversed" : "standard",
             conventions.roughnessSource == MLDN_ROUGHNESS_SOURCE_NORMALS_W ? "in normals.w" : "texture");

    for (uint32_t i = 0; i < negotiation.inputCount; i++)
        LOG_INFO("[MLDN]   {}: {}", InputName(negotiation.inputs[i].input), StatusName(negotiation.inputs[i].status));

    ApplyTunables(true);

    return true;
}

void MlDnFeature::ApplySettings(void* commandList)
{
    const auto* sdk = MlDnSdk::Api();
    const auto* config = Config::Instance();

    // Model: the history drops and the new version's defaults load
    const std::string code = config->MLDNModel.value_or_default();

    if (code == _model)
    {
        _failedModel.clear();
    }
    else if (code != _failedModel)
    {
        MlDnModelSelector selector {};
        std::string why;

        if (ModelFor(code, ModelDevice(), selector, why))
        {
            MlDnNegotiation negotiation {};
            negotiation.sType = MLDN_STYPE_NEGOTIATION;
            negotiation.size = sizeof(negotiation);

            MlDnResult result;

            {
                ScopedSkipSpoofingThread skipSpoofing {};
                auto instanceLock = MlDnSdk::InstanceLock();
                result = sdk->SetModel(_context, selector, &negotiation);
            }

            if (result >= MLDN_SUCCESS)
            {
                _model = code;
                _failedModel.clear();
                _sdkSharpness = -1.0f; // sent again: a value at the old default takes the new version's default
                _dlssReset = true;
                ReadNegotiation(negotiation);
                LOG_INFO("[MLDN] model: v{} {}", negotiation.model.family,
                         MlDnSdk::VersionString(negotiation.model.version));
                ApplyTunables(true);
            }
            else
            {
                why = sdk->GetLastError();
            }
        }

        if (code != _model)
        {
            LOG_WARN("[MLDN] model {} can't run ({}), the current model keeps running", code, why);
            _failedModel = code;
            _failedWhy = why;
        }
    }

    // The tunables the menu changed
    ApplyTunables(false);

    // DLSS, or the SDK's upscaler
    const bool dlss = PrepareDlss(commandList);
    const uint32_t hint = HintFor(config->MLDNUpscaler.value_or_default(), dlss);

    if (hint != _hint)
    {
        if (const auto result = sdk->SetSetting(_context, "sdk.upscaler.hint", hint); result < MLDN_SUCCESS)
            LOG_ERROR("[MLDN] upscaler hint {}: {} ({})", hint, sdk->GetLastError(), (int) result);

        _hint = hint;
        _dlssReset = true;
    }

    // FSR's own sharpening; the other paths sharpen through RCAS
    const float sharpness = config->MLDNSharpness.value_or_default();

    if (sharpness != _sdkSharpness)
    {
        if (const auto result = sdk->SetSetting(_context, "sdk.upscaler.sharpness", sharpness);
            result < MLDN_SUCCESS)
            LOG_ERROR("[MLDN] sharpness {}: {} ({})", sharpness, sdk->GetLastError(), (int) result);

        _sdkSharpness = sharpness;
    }

    // Why what runs isn't what was asked for
    const auto asked = config->MLDNUpscaler.value_or_default();
    std::string note;

    if (!_failedModel.empty())
        note = std::format("Model {} can't run: {}", _failedModel, _failedWhy);

    auto add = [&note](const std::string& line) { note += (note.empty() ? "" : "\n") + line; };

    if (asked == RRUpscaler::DLSS && !_dlssUsable)
        add("DLSS: " + _dlssWhy);
    else if ((asked == RRUpscaler::DLSS || (asked == RRUpscaler::Auto && _dlssUsable)) && _dlssFailed)
        add("DLSS could not start (see the log), FSR upscales");

    if ((asked == RRUpscaler::FSR4 || asked == RRUpscaler::FSR3) && _ran == MLDN_UPSCALER_MLDN_DISPLAY)
        add("FSR isn't available here, the MLDN upscaler runs instead");

    std::scoped_lock lock(_statusMutex);

    if (asked == RRUpscaler::Display && !_status.displayStage)
        add("This model has no upscaler of its own");

    _status.note = note;
}

void MlDnFeature::DescribeFrame(const NVSDK_NGX_Parameter* params, uint32_t renderWidth, uint32_t renderHeight,
                                MlDnFrameDesc& frame)
{
    unsigned int reset = 0;
    params->Get(NVSDK_NGX_Parameter_Reset, &reset);

    frame.sType = MLDN_STYPE_FRAME_DESC;
    frame.size = sizeof(frame);
    frame.renderSize = { renderWidth, renderHeight };
    frame.displaySize = { TargetWidth(), TargetHeight() };
    frame.frameIndex = _frameIndex++;
    frame.frameTimeDeltaMs = NumberOr(params, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 0.0f);
    frame.jitterX = NumberOr(params, NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
    frame.jitterY = NumberOr(params, NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
    frame.motionVectorScaleX = NumberOr(params, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
    frame.motionVectorScaleY = NumberOr(params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
    frame.preExposure = NumberOr(params, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    frame.flags = reset != 0 ? MLDN_FRAME_FLAG_RESET : 0u;

    if (Matrix(params, MLDN_NGX_WorldToView, frame.worldToView))
        frame.flags |= MLDN_FRAME_FLAG_HAS_WORLD_TO_VIEW;

    if (Matrix(params, MLDN_NGX_ViewToClip, frame.viewToClip))
        frame.flags |= MLDN_FRAME_FLAG_HAS_VIEW_TO_CLIP;
}

bool MlDnFeature::Dispatch(const MlDnFrameDesc& frame, MlDnDispatchResult& result)
{
    const auto* sdk = MlDnSdk::Api();
    result = {};
    result.sType = MLDN_STYPE_DISPATCH_RESULT;
    result.size = sizeof(result);

    if (const auto r = sdk->Dispatch(_context, &frame, &result); r < MLDN_SUCCESS || result.output == nullptr)
    {
        LOG_ERROR("[MLDN] mldnDispatch failed ({}): {}", (int) r, sdk->GetLastError());
        return false;
    }

    UpdateStatus(result.upscaler);

    // Every frame: buffers come and go with the resolution, the settings and the model. Read here because the context
    // belongs to the render thread
    uint64_t memory = 0;

    if (sdk->GetMemoryUsage(_context, &memory) >= MLDN_SUCCESS)
    {
        std::scoped_lock lock(_statusMutex);
        _status.memory = memory;
    }

    return true;
}

// What upscaled this frame. The SDK names FSR once its context exists: FSR 3.1 on GPUs without FSR 4
void MlDnFeature::UpdateStatus(uint32_t ran)
{
    std::string name;

    switch (ran)
    {
    case MLDN_UPSCALER_NONE:
        name = _dlssName.empty() ? "none (render resolution)" : _dlssName;
        break;

    case MLDN_UPSCALER_MLDN_DISPLAY:
        name = "the MLDN upscaler";
        break;

    default:
    {
        MlDnNegotiation negotiation {};
        negotiation.sType = MLDN_STYPE_NEGOTIATION;
        negotiation.size = sizeof(negotiation);

        if (MlDnSdk::Api()->GetNegotiation(_context, &negotiation) >= MLDN_SUCCESS &&
            negotiation.upscalerName != nullptr)
            name = negotiation.upscalerName;

        break;
    }
    }

    if (ran == _ran && name == _ranName && _frameIndex > 1)
        return;

    _ran = ran;
    _ranName = name;
    LOG_INFO("[MLDN] upscaled by {}", name);

    std::scoped_lock lock(_statusMutex);
    _status.ran = ran;
    _status.upscaler = name;
}
