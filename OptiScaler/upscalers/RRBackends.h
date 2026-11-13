#pragma once
#include "SysUtils.h"

#include <string>

class IFeature;

// Ray Reconstruction (NGX DLSSD) backends, chosen by [RayReconstruction] Backend: MLDN, or DLSS for OptiScaler's own
// Ray Reconstruction (NVIDIA's DLSSD, a custom DLSSD, a regular upscaler picked for it or its FSR fallback, see
// Nvngx_RR). A Ray Reconstruction handle is only ever served by one of these, and an upscaler handle never gets one,
// so the two choices stay independent (the upscaler config is never written by a Ray Reconstruction feature).
namespace RRBackends
{
// Whether the backend can serve Ray Reconstruction with this API, reason says why not
bool Available(RRBackend backend, API api, std::string* reason = nullptr);
bool AnyAvailable(API api);

// The configured backend if it is available, else the other one, Auto when none is
RRBackend Resolve(API api, RRBackend exclude = RRBackend::Auto);

// The feature a Ray Reconstruction handle gets: MLDN when it resolves, else OptiScaler's own Ray Reconstruction
Upscaler Target(API api);

// RRBackend::DLSS <-> Upscaler::DLSSD, RRBackend::MLDN <-> Upscaler::MLDN, Auto <-> Upscaler::Reset
Upscaler FeatureType(RRBackend backend);
RRBackend FromFeatureType(Upscaler upscaler);
const char* Name(RRBackend backend);

// Handles the game created for Ray Reconstruction (State::rrHandles), kept until released
void AddHandle(unsigned int handleId);
void RemoveHandle(unsigned int handleId);
bool IsHandle(unsigned int handleId);

// What a handle changes to when its backend is recreated:
// a Ray Reconstruction handle gets Target(), an upscaler handle gets the requested upscaler (state.newBackend),
// or the configured one when nothing or a Ray Reconstruction backend was requested
Upscaler ChangeTarget(unsigned int handleId, Upscaler requested, Upscaler configured, API api);

// A Ray Reconstruction feature failed to start, true when another one gets a try. MLDN hands over to OptiScaler's own
// Ray Reconstruction and isn't picked again until ResetFailures, the others go by Nvngx_RR::InitFailed
bool InitFailed(IFeature* feature, API api);

// MLDN failed to start and isn't picked until ResetFailures
bool MldnFailed();

// The failed backends get another try
void ResetFailures();
} // namespace RRBackends
