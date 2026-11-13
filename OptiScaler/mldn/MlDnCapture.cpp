#include "pch.h"

// Only in capture builds (MLDN_CAPTURE, see MlDnCapture.h); an empty unit otherwise
#ifdef MLDN_CAPTURE
#include "MlDnCapture.h"

#include "CommandListFence.h"
#include "MlDnNgxKeys.h"

#include <Config.h>
#include <Util.h>
#include <NVNGX_Parameter.h>

#include <detours/detours.h>
#include <json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace
{
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

ID3D12Resource* Resource(const NVSDK_NGX_Parameter& params, const char* key)
{
    ID3D12Resource* resource = nullptr;

    if (params.Get(key, &resource) != NVSDK_NGX_Result_Success)
        params.Get(key, (void**) &resource);

    return resource;
}

constexpr D3D12_RESOURCE_STATES kSrvState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
// Jobs waiting for the GPU. Each owns fresh readbacks, so the registry may hold more tickets for
// us than its pooled callers' 4: finished tickets stay registered until the title resets the list.
constexpr size_t kMaxPendingJobs = 4;
constexpr size_t kMaxRegisteredTickets = 12;
// Written frames waiting for the disk: a 60-frame 720p burst is about 4.3 GB and must fit whole.
constexpr uint64_t kMaxQueuedBytes = 6ull << 30;
// A recorded list that never reaches a queue (the title discarded it) is dropped after this.
constexpr uint64_t kAbandonAfterEvaluations = 240;

struct InputKey
{
    const char* name;
    const char* key;
    bool stats; // also read back for the periodic statistics
};

constexpr InputKey kInputs[] = {
    { "color", NVSDK_NGX_Parameter_Color, true },
    { "depth", NVSDK_NGX_Parameter_Depth, false },
    { "motion", NVSDK_NGX_Parameter_MotionVectors, false },
    { "normals", NVSDK_NGX_Parameter_GBuffer_Normals, true },
    { "roughness", NVSDK_NGX_Parameter_GBuffer_Roughness, true },
    { "diffuse_albedo", NVSDK_NGX_Parameter_DiffuseAlbedo, true },
    { "specular_albedo", NVSDK_NGX_Parameter_SpecularAlbedo, true },
    { "specular_hit_distance", NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance, false },
    { "specular_ray_direction_hit_distance", NVSDK_NGX_Parameter_DLSSD_SpecularRayDirectionHitDistance, false },
    { "diffuse_hit_distance", NVSDK_NGX_Parameter_DLSSD_DiffuseHitDistance, false },
    { "diffuse_ray_direction_hit_distance", NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirectionHitDistance, false },
    { "emissive", NVSDK_NGX_Parameter_GBuffer_Emissive, false },
    { "bias_mask", NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, false },
    { "sss_guide", NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide, false },
    { "disocclusion_mask", NVSDK_NGX_Parameter_GBuffer_DisocclusionMask, false },
    // DLSS-RR's own disocclusion mask key (Streamline's disocclusion mask buffer arrives here, not under GBuffer)
    { "disocclusion_mask_dlss", NVSDK_NGX_Parameter_DLSS_DisocclusionMask, false },
    { "transparency_layer", NVSDK_NGX_Parameter_DLSS_TransparencyLayer, false },
    { "material_id", NVSDK_NGX_Parameter_GBuffer_MaterialId, false },
    { "shading_model_id", NVSDK_NGX_Parameter_GBuffer_ShadingModelId, false },
    { "subsurface", NVSDK_NGX_Parameter_GBuffer_Subsurface, false },
    { "specular_mvec", NVSDK_NGX_Parameter_GBuffer_SpecularMvec, false },
    { "color_before_particles", NVSDK_NGX_Parameter_DLSSD_ColorBeforeParticles, false },
    { "color_before_transparency", NVSDK_NGX_Parameter_DLSSD_ColorBeforeTransparency, false },
    { "exposure", NVSDK_NGX_Parameter_ExposureTexture, false },
    // DLSSD post-effect guides and before/after colour pairs (nvsdk_ngx_defs_dlssd.h): a title may hand RR colour
    // with effects already applied and tell it where (Pragmata's menu is shot with heavy depth of field).
    { "color_after_particles", NVSDK_NGX_Parameter_DLSSD_ColorAfterParticles, false },
    { "color_after_transparency", NVSDK_NGX_Parameter_DLSSD_ColorAfterTransparency, false },
    { "color_before_fog", NVSDK_NGX_Parameter_DLSSD_ColorBeforeFog, false },
    { "color_after_fog", NVSDK_NGX_Parameter_DLSSD_ColorAfterFog, false },
    { "color_before_sss", NVSDK_NGX_Parameter_DLSSD_ColorBeforeScreenSpaceSubsurfaceScattering, false },
    { "color_after_sss", NVSDK_NGX_Parameter_DLSSD_ColorAfterScreenSpaceSubsurfaceScattering, false },
    { "refraction_guide", NVSDK_NGX_Parameter_DLSSD_ScreenSpaceRefractionGuide, false },
    { "color_before_refraction", NVSDK_NGX_Parameter_DLSSD_ColorBeforeScreenSpaceRefraction, false },
    { "color_after_refraction", NVSDK_NGX_Parameter_DLSSD_ColorAfterScreenSpaceRefraction, false },
    { "dof_guide", NVSDK_NGX_Parameter_DLSSD_DepthOfFieldGuide, false },
    { "color_before_dof", NVSDK_NGX_Parameter_DLSSD_ColorBeforeDepthOfField, false },
    { "color_after_dof", NVSDK_NGX_Parameter_DLSSD_ColorAfterDepthOfField, false },
    { "reflected_albedo", NVSDK_NGX_Parameter_DLSSD_ReflectedAlbedo, false },
    { "specular_ray_direction", NVSDK_NGX_Parameter_DLSSD_SpecularRayDirection, false },
    { "diffuse_ray_direction", NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirection, false },
    { "alpha", NVSDK_NGX_Parameter_DLSSD_Alpha, false },
    // Non-standard keys a research renderer may set: its diffuse and specular radiance as summed into the colour, so a
    // capture carries the exact layer split. NGX ignores keys it does not know.
    { "diffuse_layer", "MLDN.Capture.DiffuseLayer", false },
    { "specular_layer", "MLDN.Capture.SpecularLayer", false },
};

constexpr const char* kUintKeys[] = {
    NVSDK_NGX_Parameter_Width,
    NVSDK_NGX_Parameter_Height,
    NVSDK_NGX_Parameter_OutWidth,
    NVSDK_NGX_Parameter_OutHeight,
    NVSDK_NGX_Parameter_Reset,
    NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,
    NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,
    NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X,
    NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y,
    NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
    NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y,
    NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_X,
    NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_Y,
    NVSDK_NGX_Parameter_DLSS_Denoise_Mode,
    NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA,
    NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality,
    NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced,
    NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance,
    NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance,
};
constexpr const char* kIntKeys[] = {
    NVSDK_NGX_Parameter_Use_HW_Depth,
    NVSDK_NGX_Parameter_DLSS_Roughness_Mode,
};
constexpr const char* kFloatKeys[] = {
    NVSDK_NGX_Parameter_MV_Scale_X,
    NVSDK_NGX_Parameter_MV_Scale_Y,
    NVSDK_NGX_Parameter_Jitter_Offset_X,
    NVSDK_NGX_Parameter_Jitter_Offset_Y,
    NVSDK_NGX_Parameter_DLSS_Pre_Exposure,
    NVSDK_NGX_Parameter_DLSS_Exposure_Scale,
    NVSDK_NGX_Parameter_Sharpness,
};
constexpr const char* kMatrixKeys[] = {
    NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX,
    NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX,
};

enum class Kind
{
    Stats,
    Snapshot,
    Burst
};

const char* KindName(Kind kind)
{
    switch (kind)
    {
    case Kind::Stats:
        return "stats";
    case Kind::Snapshot:
        return "snapshot";
    default:
        return "burst";
    }
}

struct Texture
{
    std::string name;
    ID3D12Resource* source = nullptr; // identity only
    D3D12_RESOURCE_DESC desc {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
    UINT rows = 0;
    UINT64 rowBytes = 0;
    UINT64 totalBytes = 0;
    std::string aliasOf; // the same resource was already captured under this name
    ComPtr<ID3D12Resource> readback;
    std::vector<uint8_t> bytes; // tightly packed rows, filled once the GPU copy is proven complete
};

struct Job
{
    Kind kind = Kind::Stats;
    uint64_t sequence = 0;
    uint32_t burstIndex = 0;
    uint32_t burstLength = 0;
    MlDnCapture::EvalInfo info;
    std::string backend;
    Json scalars = Json::object();
    Json matrices = Json::object();
    std::vector<Texture> textures;
    std::shared_ptr<CommandListFence::Ticket> ticket;
    ID3D12GraphicsCommandList* list = nullptr; // identity only: OnOutput must record into the same list
    uint64_t armedAtEvaluation = 0;
    uint64_t bytes = 0;
    Json host; // OptiScaler's passes after the backend (meta.json "host")
    Json mldn; // MLDN: model, upscaler, settings (meta.json "mldn")
};

struct Capture
{
    // Render-thread state.
    std::mutex mutex;
    std::vector<std::unique_ptr<Job>> pending;
    uint64_t sequence = 0;
    uint64_t lastStatsEvaluation = 0;
    uint64_t burstSequence = 0;
    uint32_t burstRemaining = 0;
    uint32_t burstLength = 0;
    uint32_t burstIndex = 0;
    uint32_t burstGaps = 0;
    bool snapshotRequested = false;
    bool burstKeyDown = false;
    // The menu's Burst button: starts at burstAt (BurstDelay later).
    bool burstScheduled = false;
    std::chrono::steady_clock::time_point burstAt {};
    bool hooksChecked = false;
    bool hooksOk = false;
    // The job of the evaluation in progress: still recording (OnOutput may add to it) until EndEvaluate.
    std::unique_ptr<Job> open;
    // [MLDN] AutoBurst: a burst every AutoBurstSeconds while on.
    std::chrono::steady_clock::time_point lastAutoBurst {};
    std::filesystem::path sessionDir;

    // Writer thread.
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<std::unique_ptr<Job>> queue;
    uint64_t queuedBytes = 0;
    bool writerStarted = false;

    std::atomic<uint64_t> written { 0 };
    std::atomic<uint64_t> skipped { 0 };
    std::atomic<uint64_t> failed { 0 };
    std::atomic<uint64_t> statsLogged { 0 };
};

// Never destroyed: the writer thread is not joined under the loader lock at unload.
Capture& Get()
{
    static auto* capture = new Capture;
    return *capture;
}

// ---------------------------------------------------------------------------------------------
// Texel decoding, for the statistics only (offline tools decode the raw dumps themselves).

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16;
    uint32_t exponent = (h >> 10) & 0x1Fu;
    uint32_t mantissa = h & 0x3FFu;
    uint32_t bits;
    if (exponent == 0x1F)
        bits = sign | 0x7F800000u | (mantissa << 13);
    else if (exponent != 0)
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    else if (mantissa == 0)
        bits = sign;
    else
    {
        exponent = 113;
        while ((mantissa & 0x400u) == 0)
        {
            mantissa <<= 1;
            --exponent;
        }
        bits = sign | (exponent << 23) | ((mantissa & 0x3FFu) << 13);
    }
    float out;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

float Small11Or10ToFloat(uint32_t value, uint32_t mantissaBits)
{
    const uint32_t exponent = value >> mantissaBits;
    const uint32_t mantissa = value & ((1u << mantissaBits) - 1u);
    if (exponent == 31)
        return mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    if (exponent == 0)
        return std::ldexp(static_cast<float>(mantissa) / static_cast<float>(1u << mantissaBits), -14);
    return std::ldexp(1.0f + static_cast<float>(mantissa) / static_cast<float>(1u << mantissaBits),
                      static_cast<int>(exponent) - 15);
}

// Returns false for formats the statistics do not understand.
bool Decode(DXGI_FORMAT format, const uint8_t* p, float out[4])
{
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    auto f32 = [&](int i) { float v; std::memcpy(&v, p + 4 * i, 4); return v; };
    auto u16 = [&](int i) { uint16_t v; std::memcpy(&v, p + 2 * i, 2); return v; };
    switch (format)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        for (int i = 0; i < 4; ++i) out[i] = f32(i);
        return true;
    case DXGI_FORMAT_R32G32B32_FLOAT:
        for (int i = 0; i < 3; ++i) out[i] = f32(i);
        return true;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        for (int i = 0; i < 4; ++i) out[i] = HalfToFloat(u16(i));
        return true;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        for (int i = 0; i < 4; ++i) out[i] = u16(i) / 65535.0f;
        return true;
    case DXGI_FORMAT_R16G16B16A16_SNORM:
        for (int i = 0; i < 4; ++i) out[i] = std::max(static_cast<int16_t>(u16(i)) / 32767.0f, -1.0f);
        return true;
    case DXGI_FORMAT_R32G32_FLOAT:
        out[0] = f32(0);
        out[1] = f32(1);
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    {
        uint32_t v;
        std::memcpy(&v, p, 4);
        out[0] = (v & 0x3FFu) / 1023.0f;
        out[1] = ((v >> 10) & 0x3FFu) / 1023.0f;
        out[2] = ((v >> 20) & 0x3FFu) / 1023.0f;
        out[3] = (v >> 30) / 3.0f;
        return true;
    }
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    {
        // 9-bit mantissas sharing a 5-bit exponent (bias 15, no implicit one): m * 2^(e - 24). Pragmata's colour.
        uint32_t v;
        std::memcpy(&v, p, 4);
        const float s = std::ldexp(1.0f, static_cast<int>(v >> 27) - 24);
        out[0] = static_cast<float>(v & 0x1FFu) * s;
        out[1] = static_cast<float>((v >> 9) & 0x1FFu) * s;
        out[2] = static_cast<float>((v >> 18) & 0x1FFu) * s;
        out[3] = 1.0f;
        return true;
    }
    case DXGI_FORMAT_R11G11B10_FLOAT:
    {
        uint32_t v;
        std::memcpy(&v, p, 4);
        out[0] = Small11Or10ToFloat(v & 0x7FFu, 6);
        out[1] = Small11Or10ToFloat((v >> 11) & 0x7FFu, 6);
        out[2] = Small11Or10ToFloat(v >> 22, 5);
        return true;
    }
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        for (int i = 0; i < 4; ++i) out[i] = p[i] / 255.0f;
        return true;
    case DXGI_FORMAT_R8G8B8A8_SNORM:
        for (int i = 0; i < 4; ++i) out[i] = std::max(static_cast<int8_t>(p[i]) / 127.0f, -1.0f);
        return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        out[0] = p[2] / 255.0f;
        out[1] = p[1] / 255.0f;
        out[2] = p[0] / 255.0f;
        out[3] = p[3] / 255.0f;
        return true;
    case DXGI_FORMAT_R16G16_FLOAT:
        out[0] = HalfToFloat(u16(0));
        out[1] = HalfToFloat(u16(1));
        return true;
    case DXGI_FORMAT_R16G16_UNORM:
        out[0] = u16(0) / 65535.0f;
        out[1] = u16(1) / 65535.0f;
        return true;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT:
        out[0] = f32(0);
        return true;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
        out[0] = HalfToFloat(u16(0));
        return true;
    case DXGI_FORMAT_R16_UNORM:
        out[0] = u16(0) / 65535.0f;
        return true;
    case DXGI_FORMAT_R8_UNORM:
        out[0] = p[0] / 255.0f;
        return true;
    case DXGI_FORMAT_R8G8_UNORM:
        out[0] = p[0] / 255.0f;
        out[1] = p[1] / 255.0f;
        return true;
    default:
        return false;
    }
}

float Luminance(const float c[4]) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }

// ---------------------------------------------------------------------------------------------
// Statistics: one [MLDN_STATS] line per stats job.

struct View
{
    const Texture* texture = nullptr;
    uint32_t bpp = 0;
    bool Valid() const { return texture && !texture->bytes.empty() && bpp > 0; }
    bool At(uint32_t x, uint32_t y, float out[4]) const
    {
        const auto& t = *texture;
        if (x >= t.footprint.Footprint.Width || y >= t.rows)
            return false;
        return Decode(t.footprint.Footprint.Format, t.bytes.data() + y * t.rowBytes + x * bpp, out);
    }
};

View MakeView(const Job& job, const char* name)
{
    const Texture* found = nullptr;
    for (const auto& t : job.textures)
        if (t.name == name)
            found = &t;
    if (found && !found->aliasOf.empty())
        for (const auto& t : job.textures)
            if (t.name == found->aliasOf)
                found = &t;
    View view;
    if (!found || found->bytes.empty() || found->footprint.Footprint.Width == 0)
        return view;
    view.texture = found;
    view.bpp = static_cast<uint32_t>(found->rowBytes / found->footprint.Footprint.Width);
    float probe[4];
    if (!Decode(found->footprint.Footprint.Format, found->bytes.data(), probe))
        view.bpp = 0;
    return view;
}

uint32_t ScalarU(const Job& job, const char* key, uint32_t fallback)
{
    auto it = job.scalars.find(key);
    return it != job.scalars.end() && it->is_number() ? it->get<uint32_t>() : fallback;
}

void LogStats(const Job& job)
{
    const View color = MakeView(job, "color");
    if (!color.Valid())
    {
        LOG_WARN("[MLDN_STATS] eval={} colour not readable (missing or unsupported format {})", job.info.evaluation,
                 color.texture ? static_cast<int>(color.texture->footprint.Footprint.Format) : -1);
        return;
    }
    const View normals = MakeView(job, "normals");
    const View roughnessTex = MakeView(job, "roughness");
    const View diffuse = MakeView(job, "diffuse_albedo");
    const View specular = MakeView(job, "specular_albedo");

    const uint32_t baseX = ScalarU(job, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0);
    const uint32_t baseY = ScalarU(job, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0);
    const uint32_t width = std::min<uint32_t>(job.info.renderWidth, color.texture->footprint.Footprint.Width - std::min(baseX, color.texture->footprint.Footprint.Width));
    const uint32_t height = std::min<uint32_t>(job.info.renderHeight, color.texture->rows - std::min(baseY, color.texture->rows));
    if (width < 3 || height < 3)
        return;

    // Roughness: packed in the normals' alpha (mode 1), else its own texture's first channel.
    int roughnessMode = -1;
    if (auto it = job.scalars.find(NVSDK_NGX_Parameter_DLSS_Roughness_Mode); it != job.scalars.end() && it->is_number())
        roughnessMode = it->get<int>();
    const bool roughnessPacked = roughnessMode == 1 || (!roughnessTex.Valid() && normals.Valid());

    std::vector<float> lum(static_cast<size_t>(width) * height, NAN);
    std::vector<uint8_t> specularDominant(lum.size(), 0);
    uint64_t nonFinite = 0, negative = 0, fp16Overflow = 0, specularPixels = 0;
    float c[4], a[4], b[4], n[4];
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const size_t i = static_cast<size_t>(y) * width + x;
            if (!color.At(baseX + x, baseY + y, c))
                continue;
            if (!std::isfinite(c[0]) || !std::isfinite(c[1]) || !std::isfinite(c[2]))
            {
                ++nonFinite;
                continue;
            }
            if (std::max({ c[0], c[1], c[2] }) > 65504.0f)
                ++fp16Overflow;
            lum[i] = Luminance(c);
            if (lum[i] < 0.0f)
                ++negative;

            if (diffuse.Valid() && specular.Valid() && diffuse.At(baseX + x, baseY + y, a) &&
                specular.At(baseX + x, baseY + y, b))
            {
                float roughness = 1.0f;
                if (roughnessPacked && normals.At(baseX + x, baseY + y, n))
                    roughness = n[3];
                else if (roughnessTex.At(baseX + x, baseY + y, n))
                    roughness = n[0];
                if (Luminance(b) > Luminance(a) && roughness < 0.3f)
                {
                    specularDominant[i] = 1;
                    ++specularPixels;
                }
            }
        }

    std::vector<float> finite;
    finite.reserve(lum.size());
    for (float v : lum)
        if (std::isfinite(v))
            finite.push_back(v);
    if (finite.empty())
        return;
    auto percentile = [&](double q) {
        std::vector<float> copy = finite;
        const size_t k = std::min(copy.size() - 1, static_cast<size_t>(q * (copy.size() - 1)));
        std::nth_element(copy.begin(), copy.begin() + k, copy.end());
        return copy[k];
    };
    const float p50 = percentile(0.5), p99 = percentile(0.99), p999 = percentile(0.999);
    const float maxLum = *std::max_element(finite.begin(), finite.end());

    // Firefly: more than 8x the median of its 8 neighbours, with a floor at the frame median
    // so the many exactly-zero samples of a resampled (ReSTIR) signal do not make every lit
    // pixel next to them count.
    const float floorLum = std::max(p50, 1e-6f);
    uint64_t firefliesSpecular = 0, firefliesOther = 0;
    float neighbours[8];
    for (uint32_t y = 1; y + 1 < height; ++y)
        for (uint32_t x = 1; x + 1 < width; ++x)
        {
            const size_t i = static_cast<size_t>(y) * width + x;
            if (!std::isfinite(lum[i]))
                continue;
            int count = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (dx || dy)
                    {
                        const float v = lum[i + static_cast<ptrdiff_t>(dy) * width + dx];
                        if (std::isfinite(v))
                            neighbours[count++] = v;
                    }
            if (count < 4)
                continue;
            std::nth_element(neighbours, neighbours + count / 2, neighbours + count);
            if (lum[i] > 8.0f * std::max(neighbours[count / 2], floorLum))
                (specularDominant[i] ? firefliesSpecular : firefliesOther)++;
        }

    float preExposure = 1.0f;
    if (auto it = job.scalars.find(NVSDK_NGX_Parameter_DLSS_Pre_Exposure); it != job.scalars.end() && it->is_number())
        preExposure = it->get<float>();
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    const uint64_t otherPixels = pixels - specularPixels;
    LOG_INFO("[MLDN_STATS] eval={} backend={} render={}x{} base=({},{}) colorFmt={} preExposure={:.4f} "
             "nonFinite={} negative={} fp16Overflow={} lum p50={:.4g} p99={:.4g} p99.9={:.4g} max={:.4g} "
             "fireflies specular={} ({:.3f}% of {} px) other={} ({:.3f}% of {} px) roughness={}",
             job.info.evaluation, job.backend, width, height, baseX, baseY,
             static_cast<int>(color.texture->footprint.Footprint.Format), preExposure, nonFinite, negative,
             fp16Overflow, p50, p99, p999, maxLum, firefliesSpecular,
             specularPixels ? 100.0 * firefliesSpecular / specularPixels : 0.0, specularPixels, firefliesOther,
             otherPixels ? 100.0 * firefliesOther / otherPixels : 0.0, otherPixels,
             !diffuse.Valid() || !specular.Valid() ? "n/a (albedo missing)"
                                                   : (roughnessPacked ? "normals.a" : "separate"));
}

// ---------------------------------------------------------------------------------------------
// Disk output.

std::filesystem::path CaptureRoot()
{
    const auto configured = Config::Instance()->MLDNCaptureDir.value_or("");
    if (!configured.empty() && configured != "auto")
        return std::filesystem::path(string_to_wstring(configured));
    return Util::DllPath().parent_path() / L"mldn_captures";
}

std::filesystem::path SessionDir(Capture& capture)
{
    if (capture.sessionDir.empty())
    {
        const auto now = std::chrono::system_clock::now();
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm local {};
        localtime_s(&local, &t);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &local);
        const auto exe = Util::ExePath().stem().wstring();
        capture.sessionDir = CaptureRoot() / (exe + L"_" + string_to_wstring(stamp));
    }
    return capture.sessionDir;
}

void WriteJob(Capture& capture, const Job& job)
{
    char leaf[64];
    std::filesystem::path dir = SessionDir(capture);
    if (job.kind == Kind::Burst)
    {
        snprintf(leaf, sizeof(leaf), "burst_%04llu", static_cast<unsigned long long>(job.sequence));
        dir /= leaf;
        snprintf(leaf, sizeof(leaf), "f%04u", job.burstIndex);
        dir /= leaf;
    }
    else
    {
        snprintf(leaf, sizeof(leaf), "snapshot_%04llu", static_cast<unsigned long long>(job.sequence));
        dir /= leaf;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        throw std::runtime_error("cannot create " + wstring_to_string(dir.wstring()) + ": " + ec.message());

    Json textures = Json::object();
    for (const auto& t : job.textures)
    {
        Json entry;
        if (!t.aliasOf.empty())
        {
            entry["alias_of"] = t.aliasOf;
            textures[t.name] = entry;
            continue;
        }
        const std::string file = t.name + ".bin";
        std::ofstream out(dir / file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(t.bytes.data()), static_cast<std::streamsize>(t.bytes.size()));
        if (!out)
            throw std::runtime_error("write failed: " + file);
        entry["file"] = file;
        entry["format"] = static_cast<int>(t.footprint.Footprint.Format); // the copy's format (plane 0)
        entry["resource_format"] = static_cast<int>(t.desc.Format);
        entry["width"] = t.footprint.Footprint.Width;
        entry["height"] = t.rows;
        entry["row_bytes"] = t.rowBytes;
        entry["resource_flags"] = static_cast<uint32_t>(t.desc.Flags);
        entry["resource_width"] = t.desc.Width;
        entry["resource_height"] = t.desc.Height;
        textures[t.name] = entry;
    }

    Json meta;
    meta["version"] = 1;
    meta["kind"] = KindName(job.kind);
    meta["sequence"] = job.sequence;
    if (job.kind == Kind::Burst)
    {
        meta["burst_index"] = job.burstIndex;
        meta["burst_length"] = job.burstLength;
    }
    meta["evaluation"] = job.info.evaluation;
    meta["reset"] = job.info.reset;
    meta["backend"] = job.backend;
    meta["render_size"] = { job.info.renderWidth, job.info.renderHeight };
    meta["output_size"] = { job.info.outputWidth, job.info.outputHeight };
    meta["scalars"] = job.scalars;
    meta["matrices"] = job.matrices;
    meta["textures"] = textures;
    if (!job.host.is_null())
        meta["host"] = job.host;
    if (!job.mldn.is_null())
        meta["mldn"] = job.mldn;
    std::ofstream out(dir / "meta.json");
    out << meta.dump(2);
    if (!out)
        throw std::runtime_error("write failed: meta.json");
}

void WriterLoop()
{
    auto& capture = Get();
    for (;;)
    {
        std::unique_ptr<Job> job;
        {
            std::unique_lock lock(capture.queueMutex);
            capture.queueCv.wait(lock, [&] { return !capture.queue.empty(); });
            job = std::move(capture.queue.front());
            capture.queue.pop_front();
        }
        try
        {
            if (job->kind == Kind::Stats)
            {
                LogStats(*job);
                capture.statsLogged++;
            }
            else
            {
                WriteJob(capture, *job);
                capture.written++;
                if (job->kind == Kind::Snapshot)
                    LOG_INFO("[MLDN] snapshot {} written to {}", job->sequence,
                             wstring_to_string(SessionDir(capture).wstring()));
                else if (job->burstIndex + 1 == job->burstLength)
                    LOG_INFO("[MLDN] burst {} complete ({} frames) in {}", job->sequence, job->burstLength,
                             wstring_to_string(SessionDir(capture).wstring()));
            }
        }
        catch (const std::exception& error)
        {
            capture.failed++;
            LOG_ERROR("[MLDN] writer: {}", error.what());
        }
        std::scoped_lock lock(capture.queueMutex);
        capture.queuedBytes -= std::min(capture.queuedBytes, job->bytes);
    }
}

void Enqueue(Capture& capture, std::unique_ptr<Job> job)
{
    std::scoped_lock lock(capture.queueMutex);
    if (!capture.writerStarted)
    {
        std::thread(WriterLoop).detach();
        capture.writerStarted = true;
    }
    capture.queuedBytes += job->bytes;
    capture.queue.push_back(std::move(job));
    capture.queueCv.notify_one();
}

uint64_t QueuedBytes(Capture& capture)
{
    std::scoped_lock lock(capture.queueMutex);
    return capture.queuedBytes;
}

// ---------------------------------------------------------------------------------------------
// Render thread: completion, hotkeys, recording.

void Harvest(Capture& capture, uint64_t evaluation)
{
    for (auto it = capture.pending.begin(); it != capture.pending.end();)
    {
        Job& job = **it;
        const bool copied = CommandListFence::WithCompletedSnapshot(job.ticket, [&](const CommandListFence::Snapshot&) {
            for (auto& t : job.textures)
            {
                if (!t.readback)
                    continue;
                const D3D12_RANGE read { static_cast<SIZE_T>(t.footprint.Offset),
                                         static_cast<SIZE_T>(t.footprint.Offset + t.totalBytes) };
                void* mapped = nullptr;
                if (FAILED(t.readback->Map(0, &read, &mapped)) || !mapped)
                {
                    t.bytes.clear();
                    continue;
                }
                const auto* src = static_cast<const uint8_t*>(mapped) + t.footprint.Offset;
                for (UINT row = 0; row < t.rows; ++row)
                    std::memcpy(t.bytes.data() + row * t.rowBytes, src + static_cast<size_t>(row) * t.footprint.Footprint.RowPitch,
                                static_cast<size_t>(t.rowBytes));
                const D3D12_RANGE written { 0, 0 };
                t.readback->Unmap(0, &written);
            }
        });
        if (copied)
        {
            job.ticket->Abandon(); // the registry keeps the retained readbacks until they are releasable
            job.ticket.reset();
            for (auto& t : job.textures)
                t.readback.Reset();
            Enqueue(capture, std::move(*it));
            it = capture.pending.erase(it);
            continue;
        }
        if (job.ticket->Invalid() || evaluation - job.armedAtEvaluation > kAbandonAfterEvaluations)
        {
            job.ticket->Abandon();
            capture.failed++;
            LOG_WARN("[MLDN] {} {} dropped: its command list was {}", KindName(job.kind), job.sequence,
                     job.ticket->Invalid() ? "discarded or resubmitted" : "never submitted");
            it = capture.pending.erase(it);
            continue;
        }
        ++it;
    }
}

// A plain key (no modifiers); vk 0 = none.
bool KeyEdge(int vk, bool& wasDown)
{
    const bool down = vk > 0 && (GetAsyncKeyState(vk) & 0x8000);
    const bool edge = down && !wasDown;
    wasDown = down;
    return edge;
}

void ReadScalars(const NVSDK_NGX_Parameter& params, Job& job)
{
    for (const char* key : kUintKeys)
        if (unsigned int v = 0; params.Get(key, &v) == NVSDK_NGX_Result_Success)
            job.scalars[key] = v;
    for (const char* key : kIntKeys)
        if (int v = 0; params.Get(key, &v) == NVSDK_NGX_Result_Success)
            job.scalars[key] = v;
    for (const char* key : kFloatKeys)
        if (float v = 0; params.Get(key, &v) == NVSDK_NGX_Result_Success)
            job.scalars[key] = v;
    for (const char* key : kMatrixKeys)
        if (void* m = nullptr; params.Get(key, &m) == NVSDK_NGX_Result_Success && m)
        {
            const auto* f = static_cast<const float*>(m);
            job.matrices[key] = std::vector<float>(f, f + 16); // as published (float[16])
        }
}

std::unique_ptr<Job> Record(Capture& capture, Kind kind, ID3D12Device* device, ID3D12GraphicsCommandList* list,
                            const NVSDK_NGX_Parameter& params, const MlDnCapture::EvalInfo& info)
{
    auto job = std::make_unique<Job>();
    job->kind = kind;
    job->info = info;
    job->backend = info.backend ? info.backend : "";
    job->armedAtEvaluation = info.evaluation;
    ReadScalars(params, *job);

    std::vector<D3D12_RESOURCE_BARRIER> toCopy, back;
    for (const auto& input : kInputs)
    {
        if (kind == Kind::Stats && !input.stats)
            continue;
        ID3D12Resource* resource = nullptr;
        resource = Resource(params, input.key);
        if (resource == nullptr)
            continue;
        Texture t;
        t.name = input.name;
        t.source = resource;
        const auto same = std::find_if(job->textures.begin(), job->textures.end(), [&](const Texture& other) {
            return other.source == resource && other.aliasOf.empty();
        });
        if (same != job->textures.end())
        {
            t.aliasOf = same->name;
            job->textures.push_back(std::move(t));
            continue;
        }
        t.desc = resource->GetDesc();
        if (t.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || t.desc.SampleDesc.Count != 1)
            continue;
        // Footprint query on a plain description: a small-resource alignment, a swizzled layout or usage flags made
        // GetCopyableFootprints fail for most of Pragmata's inputs (only colour and depth were written).
        D3D12_RESOURCE_DESC plain = t.desc;
        plain.Alignment = 0;
        plain.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        plain.Flags = D3D12_RESOURCE_FLAG_NONE;
        device->GetCopyableFootprints(&plain, 0, 1, 0, &t.footprint, &t.rows, &t.rowBytes, &t.totalBytes);
        if (t.totalBytes == 0 || t.totalBytes == UINT64_MAX || t.rows == 0 || t.rowBytes == 0)
        {
            static bool warned[std::size(kInputs)] = {};
            const size_t idx = static_cast<size_t>(&input - kInputs);
            if (idx < std::size(kInputs) && !warned[idx])
            {
                warned[idx] = true;
                LOG_WARN("[MLDN] capture: no copyable footprint for {} (DXGI {}, layout {}, alignment {}, flags {:#x})",
                         input.name, int(t.desc.Format), int(t.desc.Layout), t.desc.Alignment, int(t.desc.Flags));
            }
            continue;
        }

        const D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC buffer {};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = t.footprint.Offset + t.totalBytes;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&t.readback))))
        {
            LOG_WARN("[MLDN] readback allocation failed for {} ({} bytes)", t.name, buffer.Width);
            continue;
        }
        t.bytes.resize(static_cast<size_t>(t.rows * t.rowBytes)); // preallocated: the snapshot copier may not allocate
        job->bytes += t.bytes.size();

        D3D12_RESOURCE_BARRIER barrier {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = kSrvState;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCopy.push_back(barrier);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        back.push_back(barrier);
        job->textures.push_back(std::move(t));
    }
    if (job->textures.empty())
        return nullptr;

    try
    {
        job->ticket = CommandListFence::Arm(device, list, kMaxRegisteredTickets);
    }
    catch (const std::exception& error)
    {
        LOG_DEBUG("[MLDN] capture skipped this frame: {}", error.what());
        return nullptr;
    }
    for (const auto& t : job->textures)
        if (t.readback)
            job->ticket->Retain(t.readback.Get());

    if (!toCopy.empty())
        list->ResourceBarrier(static_cast<UINT>(toCopy.size()), toCopy.data());
    for (const auto& t : job->textures)
    {
        if (!t.readback)
            continue;
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = t.source;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = t.readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = t.footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (!back.empty())
        list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
    job->list = list;
    return job; // still open: EndEvaluate marks the ticket recorded
}

// All of the open job's copies are in its command list: from here its ticket may be submitted.
void Finalize(Capture& capture)
{
    if (!capture.open)
        return;
    capture.open->ticket->Recorded();
    capture.pending.push_back(std::move(capture.open));
}

bool AddOutput(Job& job, ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
               D3D12_RESOURCE_STATES state)
{
    Texture t;
    t.name = "output";
    t.source = resource;
    t.desc = resource->GetDesc();
    if (t.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || t.desc.SampleDesc.Count != 1)
        return false;
    device->GetCopyableFootprints(&t.desc, 0, 1, 0, &t.footprint, &t.rows, &t.rowBytes, &t.totalBytes);
    if (t.totalBytes == 0 || t.totalBytes == UINT64_MAX || t.rows == 0 || t.rowBytes == 0)
        return false;
    const D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC buffer {};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = t.footprint.Offset + t.totalBytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&t.readback))))
        return false;
    t.bytes.resize(static_cast<size_t>(t.rows * t.rowBytes));
    job.bytes += t.bytes.size();
    job.ticket->Retain(t.readback.Get());

    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (transition) // also orders the copy after the passes that wrote the output as a UAV
        list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = resource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = t.readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = t.footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (transition)
    {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }
    job.textures.push_back(std::move(t));
    return true;
}
// ---------------------------------------------------------------------------------------------
// Submission hooks: a ticket follows its command list to the queue (ExecuteCommandLists) and learns when the game is
// done with the list (Reset). Installed with the first capture, never without developer tools.

using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_ResetCommandList = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*,
                                                          ID3D12PipelineState*);

PFN_ExecuteCommandLists o_ExecuteCommandLists = nullptr;
PFN_ResetCommandList o_ResetCommandList = nullptr;

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    const auto submissions = CommandListFence::BeforeSubmission(queue, count, lists);
    o_ExecuteCommandLists(queue, count, lists);
    CommandListFence::AfterSubmission(queue, submissions);
}

HRESULT STDMETHODCALLTYPE hkResetCommandList(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                             ID3D12PipelineState* state)
{
    const HRESULT result = o_ResetCommandList(list, allocator, state);

    if (SUCCEEDED(result))
        CommandListFence::ResetSucceeded(list);

    return result;
}

// The D3D12 runtime's queue and list implementations (all devices share them), found on throwaway objects
bool InstallHooks(ID3D12Device* device)
{
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12_COMMAND_QUEUE_DESC desc {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&list))))
        return false;

    list->Close();

    // Past a Streamline proxy to the runtime's objects
    IUnknown* realQueue = queue.Get();
    IUnknown* realList = list.Get();
    IUnknown* unwrapped = nullptr;

    if (Util::CheckForRealObject(__FUNCTION__, queue.Get(), &unwrapped))
        realQueue = unwrapped;

    unwrapped = nullptr;

    if (Util::CheckForRealObject(__FUNCTION__, list.Get(), &unwrapped))
        realList = unwrapped;

    o_ExecuteCommandLists = (PFN_ExecuteCommandLists) (*(PVOID**) realQueue)[10];
    o_ResetCommandList = (PFN_ResetCommandList) (*(PVOID**) realList)[10];

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_ExecuteCommandLists, hkExecuteCommandLists);
    DetourAttach(&(PVOID&) o_ResetCommandList, hkResetCommandList);

    if (const auto result = DetourTransactionCommit(); result != NO_ERROR)
    {
        LOG_ERROR("[MLDN] capture hooks: Detours {}", result);
        o_ExecuteCommandLists = nullptr;
        o_ResetCommandList = nullptr;
        return false;
    }

    return true;
}

bool EnsureHooks(Capture& capture, ID3D12Device* device)
{
    if (!capture.hooksChecked)
    {
        capture.hooksChecked = true;
        capture.hooksOk = InstallHooks(device);

        if (capture.hooksOk)
            LOG_INFO("[MLDN] capture armed: bursts of {} frames, output {}",
                     Config::Instance()->MLDNBurstFrames.value_or_default(), wstring_to_string(CaptureRoot().wstring()));
        else
            LOG_ERROR("[MLDN] capture unavailable: the queue / command-list hooks could not be installed");
    }

    return capture.hooksOk;
}

uint32_t BurstLength()
{
    return static_cast<uint32_t>(std::clamp(Config::Instance()->MLDNBurstFrames.value_or_default(), 1, 1024));
}

void StartBurst(Capture& capture, const char* what)
{
    capture.burstLength = BurstLength();
    capture.burstRemaining = capture.burstLength;
    capture.burstIndex = 0;
    capture.burstGaps = 0;
    capture.burstSequence = ++capture.sequence;
    LOG_INFO("[MLDN] {} {} started ({} frames)", what, capture.burstSequence, capture.burstLength);
}
} // namespace

namespace MlDnCapture
{
void OnEvaluate(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, const NVSDK_NGX_Parameter& parameters,
                const EvalInfo& info) noexcept
{
    try
    {
        auto& cfg = *Config::Instance();

        if (!cfg.RRDeveloperTools.value_or_default() || !device || !commandList)
            return;

        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);

        Finalize(capture); // an evaluation that never reached EndEvaluate (exception path)
        Harvest(capture, info.evaluation);

        const auto now = std::chrono::steady_clock::now();
        const bool keyBurst = KeyEdge(cfg.MLDNBurstKey.value_or_default(), capture.burstKeyDown);
        const bool menuBurst = capture.burstScheduled && now >= capture.burstAt;

        if ((keyBurst || menuBurst) && capture.burstRemaining == 0)
        {
            capture.burstScheduled = false;
            StartBurst(capture, "burst");
        }

        if (cfg.MLDNAutoBurst.value_or_default() && capture.burstRemaining == 0 &&
            now - capture.lastAutoBurst >=
                std::chrono::seconds(std::max(1, cfg.MLDNAutoBurstSeconds.value_or_default())))
        {
            capture.lastAutoBurst = now;
            StartBurst(capture, "auto burst");
        }

        std::optional<Kind> kind;

        if (capture.burstRemaining > 0)
        {
            kind = Kind::Burst;
        }
        else if (capture.snapshotRequested)
        {
            kind = Kind::Snapshot;
            capture.snapshotRequested = false;
        }
        else if (const int every = cfg.MLDNStatsEveryN.value_or_default();
                 every > 0 && info.evaluation >= capture.lastStatsEvaluation + static_cast<uint64_t>(every))
        {
            kind = Kind::Stats;
            capture.lastStatsEvaluation = info.evaluation;
        }

        if (!kind)
            return;

        std::unique_ptr<Job> job;

        if (EnsureHooks(capture, device) && capture.pending.size() + 1 < kMaxPendingJobs &&
            QueuedBytes(capture) < kMaxQueuedBytes)
            job = Record(capture, *kind, device, commandList, parameters, info);

        // The session folder is fixed here, under the lock: the writer thread and the menu only read it
        if (job && *kind != Kind::Stats)
            SessionDir(capture);

        if (*kind == Kind::Burst)
        {
            const uint32_t index = capture.burstIndex++;
            capture.burstRemaining--;

            if (job)
            {
                job->sequence = capture.burstSequence;
                job->burstIndex = index;
                job->burstLength = capture.burstLength;
            }
            else
            {
                capture.burstGaps++;
                capture.skipped++;
            }

            if (capture.burstRemaining == 0 && capture.burstGaps > 0)
                LOG_WARN("[MLDN] burst {}: {} of {} frames skipped (GPU or disk could not keep up); the missing "
                         "fNNNN folders are the gaps",
                         capture.burstSequence, capture.burstGaps, capture.burstLength);
        }
        else if (job)
        {
            job->sequence = *kind == Kind::Snapshot ? ++capture.sequence : 0;
        }
        else
        {
            capture.skipped++;
        }

        if (job)
            capture.open = std::move(job);
    }
    catch (const std::exception& error)
    {
        LOG_ERROR("[MLDN] capture: {}", error.what());
    }
    catch (...)
    {
        LOG_ERROR("[MLDN] capture: unknown exception");
    }
}

bool Recording(ID3D12GraphicsCommandList* commandList) noexcept
{
    try
    {
        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);
        return capture.open && capture.open->kind != Kind::Stats && capture.open->list == commandList;
    }
    catch (...)
    {
        return false;
    }
}

void OnOutput(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, ID3D12Resource* output,
              D3D12_RESOURCE_STATES state, const OutputInfo& info) noexcept
{
    try
    {
        if (!device || !commandList || !output)
            return;

        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);

        if (!capture.open || capture.open->kind == Kind::Stats || capture.open->list != commandList)
            return;

        auto& job = *capture.open;

        if (!AddOutput(job, device, commandList, output, state))
            LOG_WARN("[MLDN] output not captured for {} {}", KindName(job.kind), job.sequence);

        // What made the output: OptiScaler's passes, and for MLDN the model, the upscaler and every setting
        job.host = Json { { "rcas", info.rcas },
                          { "rcas_sharpness", info.rcasSharpness },
                          { "output_scaling", info.outputScaling } };

        if (!info.model.empty())
        {
            Json settings = Json::object();

            for (const auto& [key, value] : info.settings)
                settings[key] = value;

            job.mldn = Json { { "model", info.model },
                              { "build", info.build },
                              { "upscaler", info.upscaler },
                              { "settings", settings } };
        }
    }
    catch (const std::exception& error)
    {
        LOG_ERROR("[MLDN] output capture: {}", error.what());
    }
    catch (...)
    {
        LOG_ERROR("[MLDN] output capture: unknown exception");
    }
}

void EndEvaluate() noexcept
{
    try
    {
        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);
        Finalize(capture);
    }
    catch (...)
    {
        LOG_ERROR("[MLDN] capture: could not close the frame's job");
    }
}

std::string Status()
{
    auto& capture = Get();
    std::string s = std::format("written {}, skipped {}, failed {}, stats {}, queued {:.1f} MB", capture.written.load(),
                                capture.skipped.load(), capture.failed.load(), capture.statsLogged.load(),
                                QueuedBytes(capture) / 1048576.0);

    std::scoped_lock lock(capture.mutex);

    if (capture.burstRemaining > 0)
        s += std::format(" | burst {}: {}/{}", capture.burstSequence, capture.burstLength - capture.burstRemaining,
                         capture.burstLength);
    else if (capture.burstScheduled)
        s += std::format(" | burst in {:.1f} s",
                         std::max(0.0f, std::chrono::duration<float>(capture.burstAt - std::chrono::steady_clock::now())
                                            .count()));

    if (capture.hooksChecked && !capture.hooksOk)
        s += " | hooks failed, see the log";

    return s;
}

std::string Folder()
{
    auto& capture = Get();
    std::scoped_lock lock(capture.mutex);
    return wstring_to_string((capture.sessionDir.empty() ? CaptureRoot() : capture.sessionDir).wstring());
}

void RequestSnapshot() noexcept
{
    auto& capture = Get();
    std::scoped_lock lock(capture.mutex);
    capture.snapshotRequested = true;
}

void RequestBurst(float delaySeconds) noexcept
{
    auto& capture = Get();
    std::scoped_lock lock(capture.mutex);
    capture.burstScheduled = true;
    capture.burstAt = std::chrono::steady_clock::now() +
                      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          std::chrono::duration<float>(std::max(delaySeconds, 0.0f)));
}
} // namespace MlDnCapture
#endif // MLDN_CAPTURE
