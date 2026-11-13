#include <pch.h>
#include "FeatureProvider_Dx11.h"

#include "Util.h"
#include "Config.h"

#include "NVNGX_Parameter.h"

#include "upscalers/dlss/DLSSFeature_Dx11.h"
#include "upscalers/dlss/DLSSFeature_Dx11On12.h"
#include "upscalers/dlssd/DLSSDFeature_Dx11.h"
#include "upscalers/fsr2/FSR2Feature_Dx11.h"
#include "upscalers/fsr2/FSR2Feature_Dx11On12.h"
#include "upscalers/fsr2_212/FSR2Feature_Dx11On12_212.h"
#include "upscalers/fsr31/FSR31Feature_Dx11.h"
#include "upscalers/ffx/FFXFeature_Dx11On12.h"
#include "upscalers/xess/XeSSFeature_Dx11.h"
#include "upscalers/xess/XeSSFeature_Dx11on12.h"
#include "RRBackends.h"
#include <misc/IdentifyGpu.h>
#include <misc/CustomProviders.h>
#include <imgui/ImGuiNotify.hpp>

bool FeatureProvider_Dx11::GetFeature(Upscaler upscaler, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                      std::unique_ptr<IFeature_Dx11>* feature)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();

    // Ray Reconstruction keeps its backend in [RayReconstruction], the upscaler config stays as it is
    const bool rayReconstruction = IsRayReconstruction(upscaler);
    const auto custom = CustomProviders::Selected(API::DX11, upscaler);

    switch (upscaler)
    {
    case Upscaler::XeSS:
        *feature = std::make_unique<XeSSFeature_Dx11>(handleId, parameters);
        break;

    case Upscaler::XeSS_on12:
        *feature = std::make_unique<XeSSFeatureDx11on12>(handleId, parameters);
        break;

    case Upscaler::FSR21_on12:
        *feature = std::make_unique<FSR2FeatureDx11on12_212>(handleId, parameters);
        break;

    case Upscaler::FSR22:
        *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
        break;

    case Upscaler::FSR22_on12:
        *feature = std::make_unique<FSR2FeatureDx11on12>(handleId, parameters);
        break;

    case Upscaler::FSR31:
        *feature = std::make_unique<FSR31FeatureDx11>(handleId, parameters);
        break;

    case Upscaler::FFX_on12:
        *feature = std::make_unique<FFXFeatureDx11on12>(handleId, parameters, custom);
        break;

    case Upscaler::DLSS:
        if (primaryGpu.dlssCapable && state.NVNGX_DLSS_Path.has_value())
        {
            *feature = std::make_unique<DLSSFeatureDx11>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    case Upscaler::DLSS_on12:
        // A custom DLSS doesn't need a DLSS capable GPU
        if (!custom.empty() || (primaryGpu.dlssCapable && state.NVNGX_DLSS_Path.has_value()))
        {
            *feature = std::make_unique<DLSSFeatureDx11On12>(handleId, parameters, custom);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    case Upscaler::DLSSD:
        if (primaryGpu.dlssCapable && state.NVNGX_DLSSD_Path.has_value())
        {
            *feature = std::make_unique<DLSSDFeatureDx11>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    default:
        *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
        upscaler = Upscaler::FSR22;
        break;
    }

    bool loaded = (*feature)->ModuleLoaded();

    if (!loaded)
    {
        // Fail after the constructor
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.2" });
        *feature = std::make_unique<FSR2FeatureDx11>(handleId, parameters);
        upscaler = Upscaler::FSR22;
        loaded = true; // Assuming the fallback always loads successfully
    }

    if (!rayReconstruction)
        cfg.Dx11Upscaler = upscaler;

    return loaded;
}

bool FeatureProvider_Dx11::ChangeFeature(Upscaler upscaler, ID3D11Device* device, ID3D11DeviceContext* devContext,
                                         UINT handleId, NVSDK_NGX_Parameter* parameters,
                                         ContextData<IFeature_Dx11>* contextData)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();

    // Ray Reconstruction keeps its own backend, the upscaler request is resolved per handle (RRBackends::ChangeTarget)
    const bool rayReconstruction = RRBackends::IsHandle(handleId);

    contextData->changeBackendCounter++;

    // first release everything
    if (contextData->changeBackendCounter == 1)
    {
        // Each handle keeps its kind, Ray Reconstruction handles only get Ray Reconstruction backends
        if (contextData->changeTarget == Upscaler::Reset)
            contextData->changeTarget = RRBackends::ChangeTarget(handleId, state.newBackend,
                                                                 cfg.Dx11Upscaler.value_or_default(), API::DX11);

        if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        {
            state.fgChanged = true;
            state.clearCapturedHudlesses = true;
        }

        if (contextData->feature != nullptr)
        {
            LOG_INFO("changing backend to {0}", UpscalerDisplayName(contextData->changeTarget));

            auto* dc = contextData->feature.get();
            // Use given params if using DLSS passthrough, Ray Reconstruction backends read the game's table too
            const bool isPassthrough = IsRayReconstruction(contextData->changeTarget) ||
                                       contextData->changeTarget == Upscaler::DLSS ||
                                       contextData->changeTarget == Upscaler::DLSS_on12;

            // A retry after a failed init still has the previous ones
            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D11_DestroyParameters());

            contextData->createParams = isPassthrough ? parameters : GetNGXParameters(API::DX11, false);
            contextData->createParamsFromGame = isPassthrough;
            contextData->createParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, dc->GetFeatureFlags());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Width, dc->RenderWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Height, dc->RenderHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, dc->DisplayWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, dc->DisplayHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_PerfQualityValue, dc->PerfQualityValue());

            State::Instance().currentFeature = nullptr;

            Util::DelayedDestroy(std::move(contextData->feature));

            // LOG_TRACE("sleeping before reset of current feature for 1000ms");
            // std::this_thread::sleep_for(std::chrono::milliseconds(1000));

            // contextData->feature.reset();
            // contextData->feature = nullptr;
        }
        else
        {
            LOG_ERROR("can't find handle {0} in Dx11Contexts!", handleId);

            if (!rayReconstruction)
                state.newBackend = Upscaler::Reset;

            state.changeBackend[handleId] = false;
            contextData->changeTarget = Upscaler::Reset;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D11_DestroyParameters());

            contextData->createParams = nullptr;

            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    if (contextData->changeBackendCounter == 2)
    {
        LOG_INFO("Creating new {} upscaler", UpscalerDisplayName(contextData->changeTarget));

        contextData->feature.reset();

        if (!GetFeature(contextData->changeTarget, handleId, contextData->createParams, &contextData->feature))
        {
            LOG_ERROR("Upscaler can't created");

            // End the change, phase 3 would Init a null feature
            contextData->feature.reset();

            if (!rayReconstruction)
                state.newBackend = Upscaler::Reset;

            state.changeBackend[handleId] = false;
            contextData->changeTarget = Upscaler::Reset;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D11_DestroyParameters());

            contextData->createParams = nullptr;
            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    if (contextData->changeBackendCounter == 3)
    {
        // then init and continue
        auto initResult = contextData->feature->Init(device, devContext, contextData->createParams);

        if (cfg.Dx11DelayedInit.value_or_default())
        {
            LOG_TRACE("sleeping after new Init of new feature for 1000ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        }

        contextData->changeBackendCounter = 0;

        const auto target = contextData->changeTarget;
        contextData->changeTarget = Upscaler::Reset;

        if (!initResult || !contextData->feature->ModuleLoaded())
        {
            LOG_ERROR("init failed with {0} feature", UpscalerDisplayName(target));

            // DirectX 11 runs NVIDIA's DLSSD only, there is no other Ray Reconstruction backend to try
            if (target != Upscaler::DLSSD)
            {
                contextData->changeTarget = Upscaler::FSR22;
                state.changeBackend[handleId] = true;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.2" });
            }
            else
            {
                if (!rayReconstruction)
                    state.newBackend = Upscaler::Reset;

                state.changeBackend[handleId] = false;
            }

            return false;
        }
        else
        {
            LOG_INFO("init successful for {0}, upscaler changed", UpscalerDisplayName(target));

            // A Ray Reconstruction handle doesn't consume the upscaler request
            if (!rayReconstruction)
                state.newBackend = Upscaler::Reset;

            state.changeBackend[handleId] = false;
        }

        // if opti nvparam release it
        int optiParam = 0;
        if (!contextData->createParamsFromGame &&
            contextData->createParams->Get("OptiScaler", &optiParam) == NVSDK_NGX_Result_Success && optiParam == 1)
        {
            TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D11_DestroyParameters());
            contextData->createParams = nullptr;
        }
    }

    // if initial feature can't be inited
    state.currentFeature = contextData->feature.get();

    return true;
}
