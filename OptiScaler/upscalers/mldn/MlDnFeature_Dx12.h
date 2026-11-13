#pragma once
#include <upscalers/IFeature_Dx12.h>
#include <shaders/format_transfer/FT_Dx12.h>

#include "MlDnFeature.h"

#include <memory>
#include <string>
#include <vector>

// MLDN on DirectX 12: the game's DLSSD inputs go to nr_mldn.dll, which denoises and upscales (FSR or the model's
// display stage) and returns the display-size image, copied into the game's output format. On NVIDIA, DLSS super
// resolution can upscale instead: the SDK returns the denoised render-resolution image and NGX upscales it with the
// game's own depth, motion and jitter. OptiScaler's own passes (RCAS, output scaling) follow as usual.
class MlDnFeatureDx12 : public MlDnFeature, public IFeature_Dx12
{
  public:
    // DLSS super resolution can upscale MLDN's image on this device (nullptr: the primary GPU), reason says why not
    static bool DlssUpscalingAvailable(ID3D12Device* device, std::string* reason = nullptr);

  private:
    std::unique_ptr<FT_Dx12> _copy; // the SDK's RGBA16F result -> the game's output format
    DXGI_FORMAT _copyFormat = DXGI_FORMAT_UNKNOWN;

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

    bool CreateContext(ID3D12Device* device, const NVSDK_NGX_Parameter* params);
    bool EnsureDlss(ID3D12GraphicsCommandList* list);
    bool EvaluateDlss(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const MlDnD3D12Resource& denoised);
    void RetireDlss();
    void ReleaseRetired(bool all);

  protected:
    ID3D12Device* ModelDevice() const override { return Device; }
    bool PrepareDlss(void* commandList) override;

    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    std::optional<float> HostSharpness() override;
#ifdef MLDN_CAPTURE
    void CaptureOutputInfo(MlDnCapture::OutputInfo& info) override;
#endif

  public:
    feature_version Version() override { return _version; }
    Upscaler GetUpscalerType() const override { return Upscaler::MLDN; }
    bool IsWithDx12() override { return false; }

    MlDnFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~MlDnFeatureDx12();
};
