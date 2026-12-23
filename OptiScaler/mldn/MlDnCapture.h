#pragma once
// Capture tool for the Ray Reconstruction (DLSSD) inputs a game hands OptiScaler: training data and replay fixtures
// for MLDN. Capture only: nothing recorded here feeds back into rendering. Every capture comes with a meta.json
// (version 1) describing its resources, with "host" and "mldn" blocks for what produced the output.
//
// A build-time option: only builds with MLDN_CAPTURE (msbuild -p:MldnCapture=true, OptiScaler.vcxproj) contain it, its
// queue / command-list hooks, its [MLDN] keys and its menu controls, and the developer tools around it; release
// builds have none of it. In a capture build it runs with [RayReconstruction] DeveloperTools on, from the Denoising
// tab's Developer tools box (shown with Show advanced settings).
//
// Developer keys (written by the menu's Save): [RayReconstruction] DeveloperTools (false: the models' tuning and debug
// keys, model blobs and capture; MLDN takes model blobs only when it is on as the game starts), [RayReconstruction]
// SwitchKey (a virtual-key code that flips Ray Reconstruction between DLSS and MLDN while developer tools are on, as
// the Backend choice does; none by default), [MLDN] ExternalModels (model blobs registered at every start, paths
// separated by |; none by default).
//
// Keys ([MLDN], written by the menu's Save): CaptureDir (auto = mldn_captures next to OptiScaler), StatsEveryN (0 =
// off), BurstFrames (16), BurstDelay (3 s), BurstKey (a virtual-key code, 0x79 = F10; none by default), AutoBurst
// (false), AutoBurstSeconds (10).
//
// Modes:
//   stats    - every [MLDN] StatsEveryN evaluations (0 = off), read back colour + guides and log one [MLDN_STATS]
//              line: non-finite / FP16-overflow counts, luminance percentiles, 3x3-median fireflies.
//   snapshot - the menu's Snapshot button: every input of the next evaluation.
//   burst    - the menu's Burst button (after BurstDelay seconds, to close the menu and move) or BurstKey: BurstFrames
//              consecutive evaluations.
//   auto     - [MLDN] AutoBurst: one burst every AutoBurstSeconds.
// Snapshots and bursts also carry the evaluation's finished output (after the backend and OptiScaler's passes).
//
// Dumps go to <CaptureDir>\<exe>_<date>_<time>\<kind>_<sequence>\: one <name>.bin per input (rows tightly packed,
// native texel format, whole subresource 0, subrects applied offline) and meta.json. GPU completion is proven, never
// guessed: on D3D12 with CommandListFence tickets armed on the game's command list (the ExecuteCommandLists / Reset
// hooks go in with the first capture), on Vulkan with an event the game's command buffer sets after the copies.
//
// Vulkan: the same files. The texture's VkFormat is mapped to the DXGI format with the same texel layout ("format",
// "resource_format"), "vk_format" keeps the original; depth is its depth aspect alone. Inputs are copied out of
// SHADER_READ_ONLY_OPTIMAL and the output out of GENERAL, the layouts NGX takes them in.
#ifdef MLDN_CAPTURE
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct NVSDK_NGX_Parameter;

namespace MlDnCapture
{
struct EvalInfo
{
    uint32_t renderWidth = 0, renderHeight = 0;
    uint32_t outputWidth = 0, outputHeight = 0;
    uint64_t evaluation = 0; // the feature's evaluation counter; gaps show skipped frames
    bool reset = false;
    const char* backend = ""; // what consumes these inputs: nvidia-rr, ml
};

// What produced the output, for replays with the same settings (meta.json "mldn" and "host")
struct OutputInfo
{
    // MLDN only (empty model = not MLDN)
    std::string model; // "MLDN v7 7.0.0"
    std::string build; // the model's build name (MlDnModelInfo::build)
    std::string upscaler;  // what upscaled: "FSR 3.1.5", "DLSS 310.4.0 (preset K)", "MLDN's display stage"
    std::vector<std::pair<std::string, double>> settings; // every setting the context holds, sdk.* included

    // OptiScaler's passes after the backend
    bool rcas = false;
    float rcasSharpness = 0.0f;
    bool outputScaling = false;
};

// Call on the evaluating thread while the game's inputs are in the shader-resource state OptiScaler assumes. No-op
// unless developer tools are on and something is to be captured. Never throws. The job stays open until
// EndEvaluate
void OnEvaluate(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, const NVSDK_NGX_Parameter& parameters,
                const EvalInfo& info) noexcept;

// A snapshot or burst frame is being recorded on this list: OnOutput will take the output (the caller only fills
// OutputInfo then)
bool Recording(ID3D12GraphicsCommandList* commandList) noexcept;

// The finished output of the same evaluation, in `state`. Added to the open snapshot / burst job as "output"
void OnOutput(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, ID3D12Resource* output,
              D3D12_RESOURCE_STATES state, const OutputInfo& info) noexcept;

// Vulkan: the same three steps on the game's command buffer, inputs in SHADER_READ_ONLY_OPTIMAL, the output in
// `layout`. EndEvaluate closes the job (it records the event the job waits for)
void OnEvaluateVk(VkDevice device, VkPhysicalDevice physicalDevice, VkCommandBuffer commandBuffer,
                  const NVSDK_NGX_Parameter& parameters, const EvalInfo& info) noexcept;
bool RecordingVk(VkCommandBuffer commandBuffer) noexcept;
void OnOutputVk(VkCommandBuffer commandBuffer, VkImage output, VkFormat format, uint32_t width, uint32_t height,
                const VkImageSubresourceRange& range, VkImageLayout layout, const OutputInfo& info) noexcept;

// Closes the open job: its copies are all recorded, so its fence ticket may be submitted (Vulkan: its event is
// recorded). Must run before the game submits the command list (the end of the NGX evaluate call)
void EndEvaluate() noexcept;

// One line for the menu: frames written, skipped, queued, a burst pending or running
std::string Status();
std::string Folder(); // where this session's captures go

void RequestSnapshot() noexcept;
void RequestBurst(float delaySeconds) noexcept;
} // namespace MlDnCapture
#endif // MLDN_CAPTURE
