#include "pch.h"
#include "RRBackends.h"

#include "Config.h"
#include <misc/CustomProviders.h>
#include <misc/IdentifyGpu.h>
#include <mldn/MlDnSdk.h>
#include <upscalers/IFeature.h>
#include <upscalers/nvngx/Nvngx_RR.h>
#include <imgui/ImGuiNotify.hpp>

#include <atomic>
#include <mutex>

static std::mutex handlesMutex;

// MLDN failed to start, OptiScaler's own Ray Reconstruction serves until ResetFailures
static std::atomic<bool> mldnFailed = false;

static bool DlssAvailable(API api, std::string* reason)
{
    // A custom DLSSD or a regular upscaler picked for Ray Reconstruction runs on any GPU (DirectX 12 and Vulkan)
    if ((api == DX12 || api == Vulkan) &&
        (Nvngx_RR::Regular().has_value() || !CustomProviders::List(CustomProviders::Kind::Dlssd).empty()))
        return true;

    const char* why = nullptr;

    if (!IdentifyGpu::getPrimaryGpu().dlssCapable)
        why = "Needs an NVIDIA RTX GPU";
    else if (!Config::Instance()->DLSSEnabled.value_or_default())
        why = "DLSS is disabled ([DLSS] Enabled)";
    else if (!State::Instance().NVNGX_DLSSD_Path.has_value())
        why = "nvngx_dlssd.dll not found";

    if (why != nullptr && reason != nullptr)
        *reason = why;

    return why == nullptr;
}

static bool MldnAvailable(API api, std::string* reason)
{
    if (api != DX12 && api != Vulkan)
    {
        if (reason != nullptr)
            *reason = "DirectX 12 and Vulkan only";

        return false;
    }

    if (mldnFailed)
    {
        if (reason != nullptr)
            *reason = "Couldn't start";

        return false;
    }

    // Before the game's device exists the DLL and its models decide, then the verdict for that device (DirectX 12)
    return MlDnSdk::Usable(api == DX12 ? State::Instance().currentD3D12Device : nullptr, reason);
}

bool RRBackends::Available(RRBackend backend, API api, std::string* reason)
{
    switch (backend)
    {
    case RRBackend::DLSS:
        return DlssAvailable(api, reason);

    case RRBackend::MLDN:
        return MldnAvailable(api, reason);

    default:
        return AnyAvailable(api);
    }
}

bool RRBackends::AnyAvailable(API api) { return Resolve(api) != RRBackend::Auto; }

RRBackend RRBackends::Resolve(API api, RRBackend exclude)
{
    const bool mldnFirst = Config::Instance()->RRBackend.value_or_default() == RRBackend::MLDN;
    const RRBackend order[] = { mldnFirst ? RRBackend::MLDN : RRBackend::DLSS,
                                mldnFirst ? RRBackend::DLSS : RRBackend::MLDN };

    for (const auto backend : order)
    {
        if (backend != exclude && Available(backend, api))
            return backend;
    }

    return RRBackend::Auto;
}

Upscaler RRBackends::Target(API api)
{
    if (Resolve(api) == RRBackend::MLDN)
        return Upscaler::MLDN;

    // DirectX 11 runs NVIDIA's DLSSD only, with none available it gets the provider's fallback
    if (api != DX12 && api != Vulkan)
        return Upscaler::DLSSD;

    return Nvngx_RR::Backend(api);
}

Upscaler RRBackends::FeatureType(RRBackend backend)
{
    switch (backend)
    {
    case RRBackend::DLSS:
        return Upscaler::DLSSD;

    case RRBackend::MLDN:
        return Upscaler::MLDN;

    default:
        return Upscaler::Reset;
    }
}

RRBackend RRBackends::FromFeatureType(Upscaler upscaler)
{
    switch (upscaler)
    {
    case Upscaler::DLSSD:
        return RRBackend::DLSS;

    case Upscaler::MLDN:
        return RRBackend::MLDN;

    default:
        return RRBackend::Auto;
    }
}

const char* RRBackends::Name(RRBackend backend)
{
    switch (backend)
    {
    case RRBackend::DLSS:
        return "DLSS";

    case RRBackend::MLDN:
        return "MLDN";

    default:
        return "Auto";
    }
}

void RRBackends::AddHandle(unsigned int handleId)
{
    std::lock_guard lock(handlesMutex);
    State::Instance().rrHandles.insert(handleId);
}

void RRBackends::RemoveHandle(unsigned int handleId)
{
    std::lock_guard lock(handlesMutex);
    State::Instance().rrHandles.erase(handleId);
}

bool RRBackends::IsHandle(unsigned int handleId)
{
    std::lock_guard lock(handlesMutex);
    return State::Instance().rrHandles.contains(handleId);
}

Upscaler RRBackends::ChangeTarget(unsigned int handleId, Upscaler requested, Upscaler configured, API api)
{
    if (IsHandle(handleId))
        return Target(api);

    auto target = requested;

    const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable &&
                                  (target == Upscaler::DLSS || target == Upscaler::DLSS_on12) &&
                                  CustomProviders::Selected(api, target).empty();

    if (target == Upscaler::Reset || IsRayReconstruction(target) || dlssOnNonCapable)
        target = configured;

    // Old configs could still name DLSSD as the upscaler, the provider's default takes it
    if (IsRayReconstruction(target))
        target = Upscaler::Reset;

    return target;
}

bool RRBackends::InitFailed(IFeature* feature, API api)
{
    if (feature == nullptr || feature->GetUpscalerType() != Upscaler::MLDN)
        return Nvngx_RR::InitFailed(feature);

    mldnFailed = true;

    const auto next = UpscalerDisplayName(Target(api));
    LOG_WARN("MLDN failed for Ray Reconstruction, {} takes it until retried", next);
    ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "MLDN failed, Ray Reconstruction goes to %s",
                                next.c_str() });
    return true;
}

bool RRBackends::MldnFailed() { return mldnFailed; }

void RRBackends::ResetFailures()
{
    mldnFailed = false;
    Nvngx_RR::ResetFailures();
}
