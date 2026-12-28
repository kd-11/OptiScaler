#pragma once
// [MLDN] Per-game hooks: a table keyed by the game's exe -- a callback once OptiScaler has loaded, one at exit, and the
// game's hook sets, one per target (the API the game calls that OptiScaler stands in for). The first use: the colour as
// it was before the game's transparent passes, for games that send no such guide, handed to MLDN as its colour before
// transparency (MLDN denoises it and puts back what those passes changed). Each game's hook set is its own logic (which
// draws are see-through, the colour's habits), written from that game's frames.
//
// The settings: "Game hooks" ([MLDN] GameHooks) is the parent switch, off = no hook does anything; "Auto-detect missing
// guides" ([MLDN] AutoDetectGuides) is its child. Both are on by default: only a game whose hook set detects guides gets
// the tracking hooks, every other game is left alone. The tracking hooks go in at device creation: turned on later = a
// restart; turned off later = at once, the hooks passing every call through (nothing recorded, no guide to MLDN) until a
// restart takes them out.
//
// The rule (D3D12): watch the textures RR received as colour (up to eight, one snapshot texture each). The snapshot is
// the colour just before the first see-through draw into it (blending on, or the game's hook set says so) after its last
// write (a compute / ray-traced write seen as a UAV / copy / resolve barrier, a UAV barrier, a draw into it the hook set
// counts as a write), in GPU order: lists record in parallel, so the CPU cannot order them. Each list records a copy point
// at its first see-through draw into the colour (and again after a write in it): a copy predicated on a per-colour GPU
// flag (skipped once set) that then sets the flag; each write clears the flag where it is recorded. At RR's evaluate a
// copy of the colour itself, predicated the same way, covers frames with nothing drawn on top (then snapshot = colour),
// and the flags clear.
#include <d3d12.h>
#include <cstdint>
#include <string>

struct NVSDK_NGX_Parameter;

namespace MlDnHooks
{
// The API the game calls that OptiScaler stands in for. Every hook set is written for one: the colour it watches, the
// evaluate the snapshot is handed over at and the inputs it goes out with are that API's.
enum class Target : uint8_t
{
    Dlssd,   // DLSS Ray Reconstruction through NGX (the game's RR request, whichever backend serves it)
};

enum Flags : uint32_t
{
    kSnapshotBeforeTransparency = 1u << 0,   // this hook set detects the guide its game doesn't send
};

// This game's hook set's flags for a target (0 without one).
uint32_t GameFlags(Target target);
// Whether this game has a hook set for a target (the menu).
bool HasHookSet(Target target);

// DLL_PROCESS_ATTACH after init, with game hooks on: the entry's onLoad on its own thread (outside the loader lock).
// DLL_PROCESS_DETACH: its onExit (short, non-blocking: other threads may be gone), the lists' vtables restored.
void Start();
void Stop();

// ---- The settings as applied
bool GameHooksSetting();   // the parent switch
bool GuidesSetting();      // guide detection, as the menu shows it: on under game hooks unless turned off
bool SnapshotSetting();    // guide detection in this game: the setting on, and a hook set that detects guides

// ---- D3D12: the tracking hooks (MlDnGameHooksDx12.cpp), put in at device creation when SnapshotSetting() holds
void InstallDx12(ID3D12Device* device);
void UninstallDx12();   // before the hooks beneath them are taken out (they were attached after them)
bool Live();            // the hooks the rule needs are in place
// Whether the tracking hooks are in place as the settings ask: false = a restart applies them.
bool InPlaceAsSet();

// Called by the tracking hooks (PSOs also from pipeline library loads).
void SetHooksLive(bool live);
void OnCreateRtv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                 D3D12_CPU_DESCRIPTOR_HANDLE handle);
void OnCopyRtvs(ID3D12Device* device, UINT dstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts,
                const UINT* dstSizes, UINT srcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts, const UINT* srcSizes);
void OnCreatePso(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);
void OnCreateComputePso(ID3D12PipelineState* pso);
void OnCreatePsoStream(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC& desc);
void OnLibraryPso();   // counted (the PSO itself goes through the On*Pso above)
// A new command list, open with its initial PSO (no Reset before its first recording).
void OnCreateCommandList(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial);
// SetPipelineState1 (a state object) / SetProgram (a generic program): the blend state is not read.
void OnSetStateObject(ID3D12GraphicsCommandList* list, bool program);
// CopyResource / CopyTextureRegion (full: the whole texture): a full copy into the colour makes its source watched from
// the next frame (and the copy a transfer)
void OnCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src, const char* what, bool full);
// A list OptiScaler made: the runtime module and its SetPipelineState. The lists' own vtables (AMD's driver with the
// Agility SDK 1.618 runtime moves each list onto one at its first Close / Reset, its draws and binds going past the
// runtime): the entries the rule needs (draws, SetPipelineState(1), DispatchMesh, SetProgram) lead to this module
// first, checked after every Reset and on OMSetRenderTargets / barriers / creation.
void NoteTrackedList(ID3D12GraphicsCommandList* list);
void CheckListVtable(ID3D12GraphicsCommandList* list);
void OnObjectRelease(void* object);   // a PSO / command list / resource on its last reference
void OnReset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial);
void OnSetPso(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso);
void OnSetRenderTargets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                        BOOL singleRange);
void OnBeginRenderPass(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts);
void OnEndRenderPass(ID3D12GraphicsCommandList* list);
void OnBarrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers);
void OnEnhancedBarrier(ID3D12GraphicsCommandList* list, UINT32 groups, const D3D12_BARRIER_GROUP* barrierGroups);
// Before a draw (DrawInstanced / DrawIndexedInstanced / ExecuteIndirect with a graphics PSO / DispatchMesh) runs: may
// record a copy point into the list. count / instances: the draw's (vertices or indices, instances; ExecuteIndirect:
// its command count; DispatchMesh: its groups).
void BeforeDraw(ID3D12GraphicsCommandList* list, const char* kind, UINT count = 0, UINT instances = 0);
void OnSetPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op);
// The driver's own ResourceBarrier / SetPredication / CopyResource (the module's commands bypass the tracking hooks).
using RawBarrierFn = void (*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using RawPredicationFn = void (*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP);
using RawCopyFn = void (*)(ID3D12GraphicsCommandList*, ID3D12Resource* dst, ID3D12Resource* src);
void SetRawFns(RawBarrierFn barrier, RawPredicationFn predication, RawCopyFn copy);
// Compute calls (Dispatch; ExecuteIndirect under a compute PSO), before the driver's: each list's last kept while a hook
// set re-issues one (RE9: its merge of the diffuse and specular signals into RR's colour); the driver's own functions
// for the re-issue.
void OnDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z);
void OnExecuteIndirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT maxCount,
                       ID3D12Resource* args, UINT64 argsOffset, ID3D12Resource* count, UINT64 countOffset);
using RawDispatchFn = void (*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using RawExecuteIndirectFn = void (*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*,
                                      UINT64, ID3D12Resource*, UINT64);
void SetRawComputeFns(RawDispatchFn dispatch, RawExecuteIndirectFn executeIndirect);
// After the game's compute call (Dispatch / ExecuteIndirect) is recorded: a hook set re-issuing compute calls records
// its own here, the call's bindings and arguments still the game's (RE9: the merge re-run on its captures).
void AfterCompute(ID3D12GraphicsCommandList* list);

// The DLSSD target's evaluate (IFeature_Dx12::Evaluate for the game's RR request): the game's DLSSD hook set applied, the
// fallback copy and the flag clear recorded into RR's command list, this frame's snapshot under kSnapshotKey in the NGX
// parameters (null for a colour seen the first time, the setting off, or use false), the counters reset. use: the
// backend serving RR reads the guide (MLDN); otherwise the hooks pass every call through, as with the setting off.
constexpr const char* kSnapshotKey = "MLDN.Hook.ColorBeforeTransparency";
void OnEvaluateDlssd(NVSDK_NGX_Parameter& params, ID3D12GraphicsCommandList* commandList, bool use);

#ifdef MLDN_CAPTURE
// ---- Developer tools (capture builds)
// The debug view: the snapshot handed to MLDN in place of the colour (kShowKey; kSnapshotKey is null then).
constexpr const char* kShowKey = "MLDN.Hook.ShowInPlaceOfColor";
bool ShowSnapshot();
void SetShowSnapshot(bool on);
// Last frame's outcome; one frame's events on the colour into mldn_snapshot_trace_N.txt beside the DLL.
std::string SnapshotStatus();
void RequestTrace();
bool TraceRecording();
void OnMarker(ID3D12GraphicsCommandList* list, int op, const std::string& name);   // op: +1 begin, -1 end, 0 set
// One frame's textures of RR's colour's size, each copied when the pass writing it is done (just before the barrier
// that takes it out of the render-target / UAV state), RR's colour and the snapshot at the next evaluate; written a few
// frames later into mldn_snapshot_dump_N beside the DLL (index.txt + one raw image each), with a trace of that frame.
void RequestDump();
bool DumpBusy();
// The frame dump's commands: the driver's own Barrier (enhanced barriers) and CopyTextureRegion.
using RawEnhancedBarrierFn = void (*)(ID3D12GraphicsCommandList*, UINT32, const D3D12_BARRIER_GROUP*);
using RawCopyRegionFn = void (*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION* dst,
                                 const D3D12_TEXTURE_COPY_LOCATION* src);
void SetRawDumpFns(RawEnhancedBarrierFn barrier, RawCopyRegionFn copyRegion);
// ExecuteCommandLists, before the driver's: the dumped lists' submission order.
void OnExecuteLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
#endif
} // namespace MlDnHooks
