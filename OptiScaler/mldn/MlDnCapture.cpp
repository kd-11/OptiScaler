#include "pch.h"

// Only in capture builds (MLDN_CAPTURE, see MlDnCapture.h); an empty unit otherwise
#ifdef MLDN_CAPTURE
#include "MlDnCapture.h"

#include "CommandListFence.h"
#include "MlDnNgxKeys.h"
#include "MlDnGameHooks.h"

#include <Config.h>
#include <Util.h>
#include <NVNGX_Parameter.h>
#include "nvsdk_ngx_vk.h"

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
    // the game hooks' copy of the colour before the transparent passes (OptiScaler's, not the game's)
    { "hook_before_transparency", MlDnHooks::kSnapshotKey, false },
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

    // Vulkan: the image (identity only), its own format, and the host-readable buffer its copy lands in
    VkImage vkImage = VK_NULL_HANDLE;
    VkFormat vkFormat = VK_FORMAT_UNDEFINED;
    VkBuffer vkBuffer = VK_NULL_HANDLE;
    VkDeviceMemory vkMemory = VK_NULL_HANDLE;
    bool vkCoherent = false;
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
    std::shared_ptr<CommandListFence::Ticket> ticket; // D3D12
    const void* list = nullptr; // identity only: OnOutput must record into the same command list / buffer
    // Vulkan: the job is done once the game's command buffer has set vkEvent (recorded by Finalize after the copies)
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkPhysicalDevice vkPhysicalDevice = VK_NULL_HANDLE;
    VkCommandBuffer vkCommandBuffer = VK_NULL_HANDLE;
    VkEvent vkEvent = VK_NULL_HANDLE;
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
    bool vkArmedLogged = false;

    // Vulkan objects a command buffer may still reference: destroyed once they are surely done with
    struct VkGrave
    {
        VkDevice device = VK_NULL_HANDLE;
        VkEvent event = VK_NULL_HANDLE;
        std::vector<std::pair<VkBuffer, VkDeviceMemory>> buffers;
        std::chrono::steady_clock::time_point at {};
    };
    std::vector<VkGrave> vkGraves;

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
        if (t.vkFormat != VK_FORMAT_UNDEFINED)
            entry["vk_format"] = static_cast<int>(t.vkFormat); // "format": the DXGI format with its texel layout
        textures[t.name] = entry;
    }

    Json meta;
    meta["version"] = 1;
    meta["api"] = job.vkDevice != VK_NULL_HANDLE ? "vulkan" : "d3d12";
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

// Vulkan objects of a job that leaves: buffers whose copies are proven done go at once, the rest (the event, which the
// game's command buffer still holds, and the buffers of a job never proven done) after a while
constexpr auto kVkGraveDelay = std::chrono::seconds(5);

void BuryVk(Capture& capture, Job& job, bool copiesDone)
{
    if (job.vkDevice == VK_NULL_HANDLE)
        return;

    Capture::VkGrave grave;
    grave.device = job.vkDevice;
    grave.event = job.vkEvent;
    grave.at = std::chrono::steady_clock::now();

    for (auto& t : job.textures)
    {
        if (t.vkBuffer == VK_NULL_HANDLE)
            continue;

        if (copiesDone)
        {
            vkDestroyBuffer(job.vkDevice, t.vkBuffer, nullptr);
            vkFreeMemory(job.vkDevice, t.vkMemory, nullptr);
        }
        else
        {
            grave.buffers.emplace_back(t.vkBuffer, t.vkMemory);
        }

        t.vkBuffer = VK_NULL_HANDLE;
        t.vkMemory = VK_NULL_HANDLE;
    }

    job.vkEvent = VK_NULL_HANDLE;
    capture.vkGraves.push_back(std::move(grave));
}

void CollectVkGraves(Capture& capture)
{
    const auto now = std::chrono::steady_clock::now();

    std::erase_if(capture.vkGraves,
                  [&](Capture::VkGrave& grave)
                  {
                      if (now - grave.at < kVkGraveDelay)
                          return false;

                      for (auto& [buffer, memory] : grave.buffers)
                      {
                          vkDestroyBuffer(grave.device, buffer, nullptr);
                          vkFreeMemory(grave.device, memory, nullptr);
                      }

                      if (grave.event != VK_NULL_HANDLE)
                          vkDestroyEvent(grave.device, grave.event, nullptr);

                      return true;
                  });
}

// A Vulkan job's copies, once its event is set: true when the job is done (written or dropped)
bool HarvestVk(Capture& capture, Job& job, uint64_t evaluation, std::unique_ptr<Job>& owner)
{
    const VkResult status = vkGetEventStatus(job.vkDevice, job.vkEvent);

    if (status == VK_EVENT_SET)
    {
        for (auto& t : job.textures)
        {
            if (t.vkMemory == VK_NULL_HANDLE)
                continue;

            void* mapped = nullptr;

            if (vkMapMemory(job.vkDevice, t.vkMemory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped)
            {
                t.bytes.clear();
                continue;
            }

            if (!t.vkCoherent)
            {
                VkMappedMemoryRange range { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
                range.memory = t.vkMemory;
                range.size = VK_WHOLE_SIZE;
                vkInvalidateMappedMemoryRanges(job.vkDevice, 1, &range);
            }

            std::memcpy(t.bytes.data(), mapped, t.bytes.size()); // rows are tightly packed in the buffer too
            vkUnmapMemory(job.vkDevice, t.vkMemory);
        }

        BuryVk(capture, job, true);
        Enqueue(capture, std::move(owner));
        return true;
    }

    if (status != VK_EVENT_RESET || evaluation - job.armedAtEvaluation > kAbandonAfterEvaluations)
    {
        BuryVk(capture, job, false);
        capture.failed++;
        LOG_WARN("[MLDN] {} {} dropped: its command buffer was {}", KindName(job.kind), job.sequence,
                 status != VK_EVENT_RESET ? "lost" : "never submitted");
        return true;
    }

    return false;
}

void Harvest(Capture& capture, uint64_t evaluation)
{
    CollectVkGraves(capture);

    for (auto it = capture.pending.begin(); it != capture.pending.end();)
    {
        Job& job = **it;

        if (job.vkDevice != VK_NULL_HANDLE)
        {
            if (HarvestVk(capture, job, evaluation, *it))
                it = capture.pending.erase(it);
            else
                ++it;

            continue;
        }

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

void RecordCompletionVk(Job& job);

// All of the open job's copies are in its command list: from here its ticket may be submitted (Vulkan: the event
// that proves them done is recorded after them).
void Finalize(Capture& capture)
{
    if (!capture.open)
        return;

    if (capture.open->vkDevice != VK_NULL_HANDLE)
        RecordCompletionVk(*capture.open);
    else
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
// Vulkan recording: the same textures, copied with vkCmdCopyImageToBuffer into host-readable buffers.

struct VkTexelFormat
{
    VkFormat vk;
    DXGI_FORMAT dxgi; // the DXGI format with the same texel layout, what the offline readers decode
    uint32_t bytes;   // per texel, of the copied aspect
    bool depth = false;
    bool stencil = false;
};

constexpr VkTexelFormat kVkFormats[] = {
    { VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16 },
    { VK_FORMAT_R32G32B32_SFLOAT, DXGI_FORMAT_R32G32B32_FLOAT, 12 },
    { VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8 },
    { VK_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, 8 },
    { VK_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM, 8 },
    { VK_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT, 8 },
    { VK_FORMAT_R32G32_SFLOAT, DXGI_FORMAT_R32G32_FLOAT, 8 },
    { VK_FORMAT_A2B10G10R10_UNORM_PACK32, DXGI_FORMAT_R10G10B10A2_UNORM, 4 }, // red in the low bits, as DXGI's
    { VK_FORMAT_A2B10G10R10_UINT_PACK32, DXGI_FORMAT_R10G10B10A2_UINT, 4 },
    { VK_FORMAT_B10G11R11_UFLOAT_PACK32, DXGI_FORMAT_R11G11B10_FLOAT, 4 },
    { VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4 },
    { VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4 },
    { VK_FORMAT_R8G8B8A8_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4 },
    { VK_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, 4 },
    { VK_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT, 4 },
    { VK_FORMAT_A8B8G8R8_UNORM_PACK32, DXGI_FORMAT_R8G8B8A8_UNORM, 4 },
    { VK_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, 4 },
    { VK_FORMAT_B8G8R8A8_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4 },
    { VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, 4 },
    { VK_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM, 4 },
    { VK_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM, 4 },
    { VK_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UINT, 4 },
    { VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT, 4 },
    { VK_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, 4 },
    { VK_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, 2 },
    { VK_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_UINT, 2 },
    { VK_FORMAT_R16_SFLOAT, DXGI_FORMAT_R16_FLOAT, 2 },
    { VK_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM, 2 },
    { VK_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT, 2 },
    { VK_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, 1 },
    { VK_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, 1 },
    // Depth: the depth aspect alone (D24: depth in the low 24 bits of each 32-bit word)
    { VK_FORMAT_D32_SFLOAT, DXGI_FORMAT_D32_FLOAT, 4, true },
    { VK_FORMAT_D32_SFLOAT_S8_UINT, DXGI_FORMAT_R32_FLOAT, 4, true, true },
    { VK_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, 4, true, true },
    { VK_FORMAT_X8_D24_UNORM_PACK32, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 4, true },
    { VK_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM, 2, true },
};

const VkTexelFormat* FindVkFormat(VkFormat format)
{
    for (const auto& f : kVkFormats)
        if (f.vk == format)
            return &f;

    return nullptr;
}

const NVSDK_NGX_Resource_VK* VkResource(const NVSDK_NGX_Parameter& params, const char* key)
{
    NVSDK_NGX_Resource_VK* resource = nullptr;

    if (params.Get(key, (void**) &resource) != NVSDK_NGX_Result_Success || resource == nullptr ||
        resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || resource->Resource.ImageViewInfo.Image == nullptr)
        return nullptr;

    return resource;
}

// The texture's description, as WriteJob and the statistics read it (D3D12 terms)
bool DescribeVk(Texture& t, VkImage image, VkFormat format, uint32_t width, uint32_t height)
{
    const auto* texel = FindVkFormat(format);

    if (texel == nullptr || width == 0 || height == 0)
        return false;

    t.vkImage = image;
    t.vkFormat = format;
    t.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    t.desc.Format = texel->dxgi;
    t.desc.Width = width;
    t.desc.Height = height;
    t.desc.DepthOrArraySize = 1;
    t.desc.MipLevels = 1;
    t.desc.SampleDesc.Count = 1;
    t.footprint.Footprint.Format = texel->dxgi;
    t.footprint.Footprint.Width = width;
    t.footprint.Footprint.Height = height;
    t.footprint.Footprint.Depth = 1;
    t.footprint.Footprint.RowPitch = width * texel->bytes;
    t.rows = height;
    t.rowBytes = static_cast<UINT64>(width) * texel->bytes;
    t.totalBytes = t.rowBytes * height;
    return true;
}

// A host-readable buffer for the texture's copy, cached memory when there is some
bool CreateReadbackVk(VkDevice device, VkPhysicalDevice physicalDevice, Texture& t)
{
    VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    info.size = t.totalBytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(device, &info, nullptr, &t.vkBuffer) != VK_SUCCESS)
    {
        t.vkBuffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryRequirements requirements {};
    vkGetBufferMemoryRequirements(device, t.vkBuffer, &requirements);

    VkPhysicalDeviceMemoryProperties memory {};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memory);

    uint32_t type = UINT32_MAX;

    for (const auto wanted : { VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT })
    {
        for (uint32_t i = 0; i < memory.memoryTypeCount && type == UINT32_MAX; i++)
        {
            if ((requirements.memoryTypeBits & (1u << i)) != 0 &&
                (memory.memoryTypes[i].propertyFlags & wanted) == static_cast<VkMemoryPropertyFlags>(wanted))
                type = i;
        }
    }

    VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;

    if (type == UINT32_MAX || vkAllocateMemory(device, &allocate, nullptr, &t.vkMemory) != VK_SUCCESS ||
        vkBindBufferMemory(device, t.vkBuffer, t.vkMemory, 0) != VK_SUCCESS)
    {
        if (t.vkMemory != VK_NULL_HANDLE)
            vkFreeMemory(device, t.vkMemory, nullptr);

        vkDestroyBuffer(device, t.vkBuffer, nullptr);
        t.vkBuffer = VK_NULL_HANDLE;
        t.vkMemory = VK_NULL_HANDLE;
        return false;
    }

    t.vkCoherent = (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    t.bytes.resize(static_cast<size_t>(t.totalBytes));
    return true;
}

// Layout transitions take every aspect of a depth / stencil image, the copy only its depth
VkImageSubresourceRange TransitionRange(const VkTexelFormat& texel, VkImageSubresourceRange range)
{
    range.aspectMask = texel.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (texel.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)
                                   : VK_IMAGE_ASPECT_COLOR_BIT;
    return range;
}

VkBufferImageCopy CopyRegion(const VkTexelFormat& texel, const VkImageSubresourceRange& range, uint32_t width,
                             uint32_t height)
{
    VkBufferImageCopy region {};
    region.imageSubresource.aspectMask = texel.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = range.baseMipLevel;
    region.imageSubresource.baseArrayLayer = range.baseArrayLayer;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = { width, height, 1 };
    return region;
}

VkImageMemoryBarrier ImageBarrier(VkImage image, const VkImageSubresourceRange& range, VkAccessFlags srcAccess,
                                  VkAccessFlags dstAccess, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = range;
    return barrier;
}

void ReleaseTexturesVk(VkDevice device, Job& job)
{
    for (auto& t : job.textures)
    {
        if (t.vkBuffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, t.vkBuffer, nullptr);

        if (t.vkMemory != VK_NULL_HANDLE)
            vkFreeMemory(device, t.vkMemory, nullptr);

        t.vkBuffer = VK_NULL_HANDLE;
        t.vkMemory = VK_NULL_HANDLE;
    }
}

std::unique_ptr<Job> RecordVk(Kind kind, VkDevice device, VkPhysicalDevice physicalDevice, VkCommandBuffer cmd,
                              const NVSDK_NGX_Parameter& params, const MlDnCapture::EvalInfo& info)
{
    auto job = std::make_unique<Job>();
    job->kind = kind;
    job->info = info;
    job->backend = info.backend ? info.backend : "";
    job->armedAtEvaluation = info.evaluation;
    ReadScalars(params, *job);

    struct Copy
    {
        size_t texture;
        const VkTexelFormat* texel;
        VkImageSubresourceRange range;
    };

    std::vector<Copy> copies;
    std::vector<VkImageMemoryBarrier> toCopy, back;

    for (const auto& input : kInputs)
    {
        if (kind == Kind::Stats && !input.stats)
            continue;

        const auto* resource = VkResource(params, input.key);

        if (resource == nullptr)
            continue;

        const auto& view = resource->Resource.ImageViewInfo;
        Texture t;
        t.name = input.name;
        t.vkImage = view.Image;

        const auto same = std::find_if(job->textures.begin(), job->textures.end(), [&](const Texture& other) {
            return other.vkImage == view.Image && other.aliasOf.empty();
        });

        if (same != job->textures.end())
        {
            t.aliasOf = same->name;
            job->textures.push_back(std::move(t));
            continue;
        }

        if (!DescribeVk(t, view.Image, view.Format, view.Width, view.Height))
        {
            static bool warned[std::size(kInputs)] = {};
            const size_t idx = static_cast<size_t>(&input - kInputs);

            if (idx < std::size(kInputs) && !warned[idx])
            {
                warned[idx] = true;
                LOG_WARN("[MLDN] capture: {} not captured (VkFormat {}, {}x{})", input.name, int(view.Format),
                         view.Width, view.Height);
            }

            continue;
        }

        if (!CreateReadbackVk(device, physicalDevice, t))
        {
            LOG_WARN("[MLDN] readback allocation failed for {} ({} bytes)", t.name, t.totalBytes);
            continue;
        }

        job->bytes += t.bytes.size();

        const auto* texel = FindVkFormat(view.Format);
        const auto range = TransitionRange(*texel, view.SubresourceRange);
        toCopy.push_back(ImageBarrier(view.Image, range, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
        back.push_back(ImageBarrier(view.Image, range, 0, VK_ACCESS_SHADER_READ_BIT,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        copies.push_back({ job->textures.size(), texel, view.SubresourceRange });
        job->textures.push_back(std::move(t));
    }

    if (copies.empty())
    {
        ReleaseTexturesVk(device, *job);
        return nullptr;
    }

    VkEventCreateInfo eventInfo { VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };

    if (vkCreateEvent(device, &eventInfo, nullptr, &job->vkEvent) != VK_SUCCESS)
    {
        LOG_DEBUG("[MLDN] capture skipped this frame: no event");
        ReleaseTexturesVk(device, *job);
        return nullptr;
    }

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, static_cast<uint32_t>(toCopy.size()), toCopy.data());

    for (const auto& copy : copies)
    {
        const auto& t = job->textures[copy.texture];
        const auto region = CopyRegion(*copy.texel, copy.range, static_cast<uint32_t>(t.desc.Width), t.desc.Height);
        vkCmdCopyImageToBuffer(cmd, t.vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.vkBuffer, 1, &region);
    }

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, static_cast<uint32_t>(back.size()), back.data());

    job->vkDevice = device;
    job->vkPhysicalDevice = physicalDevice;
    job->vkCommandBuffer = cmd;
    job->list = cmd;
    return job; // still open: EndEvaluate records the event
}

bool AddOutputVk(Job& job, VkCommandBuffer cmd, VkImage image, VkFormat format, uint32_t width, uint32_t height,
                 const VkImageSubresourceRange& subresources, VkImageLayout layout)
{
    Texture t;
    t.name = "output";

    if (!DescribeVk(t, image, format, width, height) ||
        !CreateReadbackVk(job.vkDevice, job.vkPhysicalDevice, t))
        return false;

    job.bytes += t.bytes.size();

    const auto* texel = FindVkFormat(format);
    const auto range = TransitionRange(*texel, subresources);

    // GENERAL is copyable as it is: the barrier only orders the copy after the passes that wrote the output
    const VkImageLayout copyLayout =
        layout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const auto before = ImageBarrier(image, range, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, layout,
                                     copyLayout);
    const auto after =
        ImageBarrier(image, range, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, copyLayout, layout);

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &before);

    const auto region = CopyRegion(*texel, subresources, width, height);
    vkCmdCopyImageToBuffer(cmd, image, copyLayout, t.vkBuffer, 1, &region);

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &after);

    job.textures.push_back(std::move(t));
    return true;
}

// Every copy of the job is in the command buffer: they are made visible to the host, then the event is set
void RecordCompletionVk(Job& job)
{
    VkMemoryBarrier toHost { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(job.vkCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                         &toHost, 0, nullptr, 0, nullptr);
    vkCmdSetEvent(job.vkCommandBuffer, job.vkEvent, VK_PIPELINE_STAGE_TRANSFER_BIT);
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

// What this evaluation records, for both APIs: a burst frame, a snapshot, statistics or nothing. ready() says the API
// can capture (D3D12: its hooks are in), record(kind) makes the job. Under the capture lock
template <typename ReadyFn, typename RecordFn>
void Schedule(Capture& capture, const MlDnCapture::EvalInfo& info, ReadyFn&& ready, RecordFn&& record)
{
    auto& cfg = *Config::Instance();

    Finalize(capture); // an evaluation that never reached EndEvaluate (exception path)
    Harvest(capture, info.evaluation);

    {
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

        if (ready() && capture.pending.size() + 1 < kMaxPendingJobs && QueuedBytes(capture) < kMaxQueuedBytes)
            job = record(*kind);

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
}

// What made the output: OptiScaler's passes, and for MLDN the model, the upscaler and every setting
void DescribeOutput(Job& job, const MlDnCapture::OutputInfo& info)
{
    job.host = Json { { "rcas", info.rcas },
                      { "rcas_sharpness", info.rcasSharpness },
                      { "output_scaling", info.outputScaling } };

    if (info.model.empty())
        return;

    Json settings = Json::object();

    for (const auto& [key, value] : info.settings)
        settings[key] = value;

    job.mldn =
        Json { { "model", info.model }, { "build", info.build }, { "upscaler", info.upscaler }, { "settings", settings } };
}
} // namespace

namespace MlDnCapture
{
void OnEvaluate(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, const NVSDK_NGX_Parameter& parameters,
                const EvalInfo& info) noexcept
{
    try
    {
        if (!Config::Instance()->RRDeveloperTools.value_or_default() || !device || !commandList)
            return;

        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);

        Schedule(
            capture, info, [&] { return EnsureHooks(capture, device); },
            [&](Kind kind) { return Record(capture, kind, device, commandList, parameters, info); });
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

void OnEvaluateVk(VkDevice device, VkPhysicalDevice physicalDevice, VkCommandBuffer commandBuffer,
                  const NVSDK_NGX_Parameter& parameters, const EvalInfo& info) noexcept
{
    try
    {
        if (!Config::Instance()->RRDeveloperTools.value_or_default() || device == VK_NULL_HANDLE ||
            physicalDevice == VK_NULL_HANDLE || commandBuffer == VK_NULL_HANDLE)
            return;

        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);

        // Vulkan needs no hooks: the event recorded after the copies proves them done
        const auto ready = [&]
        {
            if (!capture.vkArmedLogged)
            {
                capture.vkArmedLogged = true;
                LOG_INFO("[MLDN] capture armed (Vulkan): bursts of {} frames, output {}",
                         Config::Instance()->MLDNBurstFrames.value_or_default(),
                         wstring_to_string(CaptureRoot().wstring()));
            }

            return true;
        };

        Schedule(capture, info, ready,
                 [&](Kind kind) { return RecordVk(kind, device, physicalDevice, commandBuffer, parameters, info); });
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

        DescribeOutput(job, info);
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

bool RecordingVk(VkCommandBuffer commandBuffer) noexcept
{
    try
    {
        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);
        return capture.open && capture.open->kind != Kind::Stats && capture.open->vkDevice != VK_NULL_HANDLE &&
               capture.open->list == commandBuffer;
    }
    catch (...)
    {
        return false;
    }
}

void OnOutputVk(VkCommandBuffer commandBuffer, VkImage output, VkFormat format, uint32_t width, uint32_t height,
                const VkImageSubresourceRange& range, VkImageLayout layout, const OutputInfo& info) noexcept
{
    try
    {
        if (commandBuffer == VK_NULL_HANDLE || output == VK_NULL_HANDLE)
            return;

        auto& capture = Get();
        std::scoped_lock lock(capture.mutex);

        if (!capture.open || capture.open->kind == Kind::Stats || capture.open->vkDevice == VK_NULL_HANDLE ||
            capture.open->list != commandBuffer)
            return;

        auto& job = *capture.open;

        if (!AddOutputVk(job, commandBuffer, output, format, width, height, range, layout))
            LOG_WARN("[MLDN] output not captured for {} {} (VkFormat {})", KindName(job.kind), job.sequence,
                     int(format));

        DescribeOutput(job, info);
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
