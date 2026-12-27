#pragma once
#include <upscalers/IFeature.h>

#include <mldn/MlDnSdk.h>
#include <mldn/MlDnCapture.h>

#include <mutex>
#include <span>
#include <string>
#include <vector>

// MLDN as a Ray Reconstruction backend ([RayReconstruction] Backend), the part every graphics API shares: the context
// and its model, the [MLDN] settings applied on the game's render thread at the start of each frame, the model's
// tunables, the frame description and the status the menu reads (it only writes the config and reads GetStatus()).
// MlDnFeatureDx12 and MlDnFeatureVk add their API's device, inputs, dispatch and output copy.
class MlDnFeature : public virtual IFeature
{
  public:
    // A tunable of the running model (mldnEnumerateSettings, family keys), with its value when last applied
    struct Setting
    {
        std::string key; // v7.detail.mode
        std::string label;
        std::string description;
        std::string unit;
        uint32_t type = MLDN_SETTING_TYPE_FLOAT;
        uint32_t category = MLDN_SETTING_CATEGORY_USER;
        uint32_t flags = 0;
        double minValue = 0.0;
        double maxValue = 0.0;
        double defaultValue = 0.0;
        double value = 0.0;
        std::vector<std::string> enumNames;
        std::vector<int32_t> enumValues;
    };

    // What runs, for the menu
    struct Status
    {
        std::vector<Setting> tunables; // empty: the model runs its defaults
        std::string model;    // "MLDN v7 7.0.0"
        std::string upscaler; // what upscaled the last frame: "FSR 3.1.5", "DLSS 310.4.0 (preset K)", ...
        std::string derived;  // inputs the SDK derives because the game doesn't send them
        std::string note;     // why something the menu asks for isn't what runs, empty when it is
        uint32_t ran = MLDN_UPSCALER_AUTO; // MlDnUpscaler of the last frame, NONE = DLSS upscaled
        bool displayStage = false;         // the model has its own display stage
        uint64_t memory = 0; // bytes of GPU memory MLDN holds, without the upscaler's own. 0 before the first frame
    };

    Status GetStatus() const;

    // Every DLSSD input MLDN takes: the SDK input, the NGX resource and its subrect base
    struct InputKey
    {
        uint32_t input;
        const char* resource;
        const char* baseX;
        const char* baseY;
    };

    static std::span<const InputKey> InputKeys();
    // Whether this frame takes the entry (some depend on the game or on what else it sends)
    static bool UseInput(const InputKey& key, const NVSDK_NGX_Parameter* p);
    static const char* InputName(uint32_t input);

    // Games publish some numbers as unsigned int, some as int, some as float
    static bool Number(const NVSDK_NGX_Parameter* p, const char* key, float& out);
    static float NumberOr(const NVSDK_NGX_Parameter* p, const char* key, float fallback);

    // DLSS super resolution can upscale MLDN's image on the adapter with this LUID (nullptr: the primary GPU), reason
    // says why not
    static bool DlssAvailable(const LUID* adapter, std::string* reason = nullptr);
    // This feature's device runs it, reason says why not
    bool DlssUsable(std::string* reason = nullptr) const
    {
        if (!_dlssUsable && reason != nullptr)
            *reason = _dlssWhy;

        return _dlssUsable;
    }

  protected:
    MlDnFeature(unsigned int handleId, NVSDK_NGX_Parameter* parameters);
    ~MlDnFeature() override;

#ifdef MLDN_CAPTURE
    // A captured frame (capture builds): the model, what upscaled it, and every setting the context holds (sdk.*
    // included), so a replay through the SDK can run it the same way
    void FillCaptureInfo(MlDnCapture::OutputInfo& info);
#endif

    MlDnContext _context = nullptr;
    feature_version _version {};
    MlDnExtent2D _maxRender {};

    uint32_t _frameIndex = 0;
    bool _loggedInputs = false;

    // The [MLDN] settings as the context runs them
    std::string _model;       // the Model code it runs ("auto", "7.0.0")
    std::string _failedModel; // a code that can't run, not retried until the config changes
    std::string _failedWhy;
    uint32_t _hint = MLDN_UPSCALER_AUTO;
    float _sdkSharpness = -1.0f;
    uint32_t _ran = MLDN_UPSCALER_AUTO; // what upscaled the last frame
    std::string _ranName;
    std::string _build; // the running model's build name, for captures

    // The model's tunables and the [MLDN.Settings] revision they were last applied from
    std::vector<Setting> _tunables;
    uint64_t _tunablesRevision = 0;

    // DLSS super resolution on the denoised image, where the API's feature runs it
    bool _dlssUsable = false; // this device can run it
    std::string _dlssWhy;     // why not
    bool _dlssFailed = false; // it failed, FSR serves Auto and DLSS until the feature is recreated
    bool _dlssReset = true;   // its history is stale (new, or MLDN switched away and back)
    std::string _dlssName;

    mutable std::mutex _statusMutex;
    Status _status;

    // The API's part. The device models are judged for (nullptr: no device verdict)
    virtual ID3D12Device* ModelDevice() const { return nullptr; }
    // DLSS upscales when the menu asks for it, or for Auto, on a device that runs it, unless it failed
    bool WantDlss() const;
    // Whether DLSS upscales this frame, set up for it (commandList: the API's). The default never does
    virtual bool PrepareDlss(void* commandList) { return false; }

    // A context for device (MlDnD3D12Device or MlDnVkDevice); chain: more create structs after the conventions
    bool CreateContext(const void* device, const void* chain, const NVSDK_NGX_Parameter* params);
    void DestroyContext();

    // The [MLDN] settings into the context, before this frame's dispatch (the render thread owns the context)
    void ApplySettings(void* commandList);

    // The frame's API-neutral description: sizes, jitter, motion scale, exposure, matrices, reset
    void DescribeFrame(const NVSDK_NGX_Parameter* params, uint32_t renderWidth, uint32_t renderHeight,
                       MlDnFrameDesc& frame);
    // mldnDispatch, and what upscaled the frame into the status. False (logged) when it failed
    bool Dispatch(const MlDnFrameDesc& frame, MlDnDispatchResult& result);

  private:
    void ReadNegotiation(const MlDnNegotiation& negotiation);
    void ReadTunables();
    void ApplyTunables(bool modelChanged);
    void UpdateStatus(uint32_t ran);
};
