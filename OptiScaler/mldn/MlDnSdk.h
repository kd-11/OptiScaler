#pragma once
#include "SysUtils.h"

#include <nr_mldn_d3d12.h>
#include <nr_mldn_loader.h>

#include <mutex>
#include <string>
#include <vector>

// MLDN through nr_mldn.dll: loaded at run time (nr_mldn_loader.h) from OptiScaler's DLL folder (the OptiScaler
// folder, next to the FidelityFX DLLs) or next to OptiScaler itself, one instance for the process. Nothing links the SDK, so without the DLL MLDN reads as unavailable and OptiScaler behaves as upstream.
// Calls that look at the adapter run without OptiScaler's GPU spoofing, the SDK has to see the real vendor.
namespace MlDnSdk
{
struct Model
{
    MlDnModelSelector id {};
    std::string name;        // "MLDN v7.5", capture builds add the version: "MLDN v7.5 7.5.0"
    std::string displayName; // "MLDN v7.5" (MlDnModelInfo::displayName)
    std::string build; // the model's build name (MlDnModelInfo::build)
    uint32_t status = MLDN_MODEL_STATUS_STABLE;
    uint32_t verdict = MLDN_VERDICT_COMPATIBLE;
    uint32_t capabilities = 0;
    uint32_t settingCount = 0;
    uint32_t autoRoles = 0; // MlDnModelAutoRole: the automatic choices that may pick it (0 from an older DLL)
    std::string verdictReason;
};

// [MLDN] Model codes for the automatic choices: the SDK's default, and its performance / quality preferences
inline constexpr const char* kModelAuto = "auto";
inline constexpr const char* kModelAutoPerformance = "auto-performance";
inline constexpr const char* kModelAutoQuality = "auto-quality";

// The model an automatic choice picks from this list, as the DLL picks it (preference 0 = the default): the newest
// stable model of the newest family among those the preference may pick, else the default. nullptr: none
const Model* AutoPick(const std::vector<Model>& models, uint32_t preference);

// Loads the DLL and creates the instance on the first call, later calls return that result. reason says why not
bool Load(std::string* reason = nullptr);

// nullptr until Load succeeded
const MlDnLoader* Api();
MlDnInstance Instance();

// "nr_mldn 0.0.1, contract 0.0.1", empty until loaded
std::string Version();

// The models the instance offers, with their verdict for this device (nullptr: no device verdict). Cached per device
std::vector<Model> Models(ID3D12Device* device);

// At least one model can run on this device, reason says why not
bool Usable(ID3D12Device* device, std::string* reason = nullptr);

std::string VersionString(uint32_t packed);

#ifdef MLDN_CAPTURE
// Developer tools, capture builds only.
// The instance was created with developer tools on ([RayReconstruction] DeveloperTools) by the developer build of
// nr_mldn.dll: it takes model blobs
bool Developer();

// The loaded nr_mldn.dll is the developer build (model blobs, the tuning and debug keys); the public build has none
bool DeveloperDll();

// Registers a model blob (status development, above the embedded versions of its family) and lists it from now on.
// result: its name, or why not
bool RegisterModel(const std::wstring& path, std::string* result);
#endif

// Held around the calls that read or change the instance's models (context creation, mldnSetModel, registering).
// Take it after any other MlDnSdk call, never while calling one
std::unique_lock<std::mutex> InstanceLock();
} // namespace MlDnSdk
