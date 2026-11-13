#pragma once

template <typename FeatureType> struct ContextData
{
    std::unique_ptr<FeatureType> feature;
    NVSDK_NGX_Parameter* createParams = nullptr;
    int changeBackendCounter = 0;
    // Backend this handle is changing to, fixed for the whole change. Reset = resolved when the change starts
    Upscaler changeTarget = Upscaler::Reset;
    UINT64 lastEvalFrame = 0;
};
