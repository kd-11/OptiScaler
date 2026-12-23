#pragma once
#include <upscalers/IFeature_Vk.h>
#include <shaders/resource_copy/RC_Vk.h>

#include "MlDnFeature.h"

#include <nr_mldn_vulkan.h>

#include <memory>
#include <string>
#include <vector>

// MLDN on Vulkan: the game's DLSSD images go to nr_mldn.dll's Vulkan path, which denoises and upscales (FSR 3.1 through
// FidelityFX's Vulkan library, or the model's display stage), and its RGBA16F result is copied into the game's output
// in the output's own format. On NVIDIA, DLSS super resolution can upscale instead: the SDK returns the denoised
// render-resolution image and NGX upscales it with the game's own depth, motion and jitter. Inputs arrive as NGX hands
// them on Vulkan: in SHADER_READ_ONLY_OPTIMAL, the output in GENERAL. The game's device has the extensions and
// features MLDN, FidelityFX and NGX need: OptiScaler adds them when it is created. OptiScaler's own passes (RCAS,
// output scaling) follow as usual.
class MlDnFeatureVk : public MlDnFeature, public IFeature_Vk
{
  public:
    // DLSS super resolution can upscale MLDN's image on this physical device (VK_NULL_HANDLE: the primary GPU), reason
    // says why not
    static bool DlssUpscalingAvailable(VkPhysicalDevice physicalDevice, std::string* reason = nullptr);

  private:
    std::unique_ptr<ResourceCopy_Vk> _copy; // the SDK's result -> the game's output format

    // A view of the SDK's result for the copy and for DLSS, made again when the SDK's image changes
    VkImage _resultImage = VK_NULL_HANDLE;
    VkImageView _resultView = VK_NULL_HANDLE;

    // DLSS super resolution on the denoised image
    NVSDK_NGX_Handle* _dlss = nullptr;
    uint32_t _dlssPreset = 0; // the preset it was created with
    MlDnExtent2D _dlssRender {};

    // DLSS features no longer used, released once the GPU is done with their last frame
    struct Retired
    {
        NVSDK_NGX_Handle* handle;
        uint32_t frame;
    };
    std::vector<Retired> _retired;

    // What the game's device was created with, for the SDK (MlDnVkDevice.enabledExtensions / enabledFeatures)
    std::vector<std::string> _extensions;
    std::vector<const char*> _extensionNames;
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR _coopFeatures {};
    VkPhysicalDeviceVulkan13Features _features13 {};
    VkPhysicalDeviceVulkan12Features _features12 {};
    VkPhysicalDeviceFeatures2 _features {};

    bool CreateContext(const NVSDK_NGX_Parameter* params);
    VkImageView ResultView(VkImage image);
    void ReleaseResultView();

    bool EnsureDlss(VkCommandBuffer cmd);
    bool EvaluateDlss(VkCommandBuffer cmd, NVSDK_NGX_Parameter* params, const MlDnVkImage& denoised,
                      MlDnExtent2D size);
    void RetireDlss();
    void ReleaseRetired(bool all);

  protected:
    bool PrepareDlss(void* commandList) override;
    std::optional<float> HostSharpness() override;
#ifdef MLDN_CAPTURE
    void CaptureOutputInfo(MlDnCapture::OutputInfo& info) override { FillCaptureInfo(info); }
#endif

    bool InitInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters) override;

  public:
    feature_version Version() override { return _version; }
    Upscaler GetUpscalerType() const override { return Upscaler::MLDN; }

    MlDnFeatureVk(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~MlDnFeatureVk();
};
