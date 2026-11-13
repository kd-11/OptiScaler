#pragma once
#include "SysUtils.h"

#include <string>

// Ray Reconstruction (NGX DLSSD) backends, chosen by [RayReconstruction] Backend.
// A Ray Reconstruction handle is only ever served by one of these, and an upscaler handle never gets one,
// so the two choices stay independent (the upscaler config is never written by a Ray Reconstruction feature).
namespace RRBackends
{
// Whether the backend can serve Ray Reconstruction with this API, reason says why not
bool Available(RRBackend backend, API api, std::string* reason = nullptr);
bool AnyAvailable(API api);

// The configured backend if it is available, else the other one, Auto when none is
RRBackend Resolve(API api, RRBackend exclude = RRBackend::Auto);

// RRBackend::DLSS <-> Upscaler::DLSSD, RRBackend::MLDN <-> Upscaler::MLDN, Auto <-> Upscaler::Reset
Upscaler FeatureType(RRBackend backend);
RRBackend FromFeatureType(Upscaler upscaler);
const char* Name(RRBackend backend);

// Handles the game created for Ray Reconstruction, kept until released
void AddHandle(unsigned int handleId);
void RemoveHandle(unsigned int handleId);
bool IsHandle(unsigned int handleId);

// What a handle changes to when its backend is recreated:
// a Ray Reconstruction handle gets the resolved RR backend, an upscaler handle gets the requested upscaler
// (state.newBackend), or the configured one when nothing or a Ray Reconstruction backend was requested
Upscaler ChangeTarget(unsigned int handleId, Upscaler requested, Upscaler configured, API api);

// Next try for a Ray Reconstruction handle whose backend failed: the other RR backend if there is one.
// Reset when there is none, then the caller falls back as it does for upscalers
Upscaler NextAfterFailure(Upscaler failed, API api);
} // namespace RRBackends
