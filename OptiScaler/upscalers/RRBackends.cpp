#include "pch.h"
#include "RRBackends.h"

#include "Config.h"
#include <misc/IdentifyGpu.h>
#include <mldn/MlDnSdk.h>

#include <mutex>
#include <unordered_set>

static std::mutex handlesMutex;
static std::unordered_set<unsigned int> rrHandles;

static bool DlssAvailable(std::string* reason)
{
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

    // Before the game's device exists the DLL and its models decide, then the verdict for that device (DirectX 12)
    return MlDnSdk::Usable(api == DX12 ? State::Instance().currentD3D12Device : nullptr, reason);
}

bool RRBackends::Available(RRBackend backend, API api, std::string* reason)
{
    switch (backend)
    {
    case RRBackend::DLSS:
        return DlssAvailable(reason);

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
    rrHandles.insert(handleId);
}

void RRBackends::RemoveHandle(unsigned int handleId)
{
    std::lock_guard lock(handlesMutex);
    rrHandles.erase(handleId);
}

bool RRBackends::IsHandle(unsigned int handleId)
{
    std::lock_guard lock(handlesMutex);
    return rrHandles.contains(handleId);
}

Upscaler RRBackends::ChangeTarget(unsigned int handleId, Upscaler requested, Upscaler configured, API api)
{
    if (IsHandle(handleId))
    {
        // With no backend available DLSSD gets the provider's fallback, as it always did
        const auto target = FeatureType(Resolve(api));
        return target == Upscaler::Reset ? Upscaler::DLSSD : target;
    }

    auto target = requested;

    const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable &&
                                  (target == Upscaler::DLSS || target == Upscaler::DLSS_on12);

    if (target == Upscaler::Reset || IsRayReconstruction(target) || dlssOnNonCapable)
        target = configured;

    // Old configs could still name DLSSD as the upscaler, the provider's default takes it
    if (IsRayReconstruction(target))
        target = Upscaler::Reset;

    return target;
}

Upscaler RRBackends::NextAfterFailure(Upscaler failed, API api)
{
    if (!IsRayReconstruction(failed))
        return Upscaler::Reset;

    return FeatureType(Resolve(api, FromFeatureType(failed)));
}
