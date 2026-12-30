#include "pch.h"
#include "MlDnGameHooks.h"

#include "Config.h"
#include "Util.h"
#include "NVNGX_Parameter.h"
#include "MlDnHookSubtract_cs.h"
#include "MlDnNgxKeys.h"

#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace MlDnHooks
{
namespace
{
// ---- What the hooks know of a PSO (registered at its creation)
struct PsoInfo
{
    uint8_t blend = 0;       // render target slots the PSO blends into
    uint8_t write = 0;       // slots it writes (write mask not 0)
    bool compute = false;    // a compute PSO (an ExecuteIndirect under it dispatches)
    uint8_t depth = 0;       // bit 0: the depth state given, bit 1: depth test, bit 2: depth write
    uint8_t depthFunc = 0;   // D3D12_COMPARISON_FUNC
    uint64_t ps = 0;         // the pixel shader: its container digest (the trace)
};

// ---- The hook sets: one per game and target. A target is the API the game calls that OptiScaler stands in for (Target
// in the header): the colour watched, the evaluate the snapshot is handed over at and the inputs it goes out with are
// that API's, so every set is written for one (today all DLSSD). Each game's set is its own logic, written from its
// frames,
// not a rule meant to fit other games: which draws into the colour are see-through, whether RR's colour changes texture
// (adoption), whether it is a copy of the target the frame is drawn into (that target watched with it).

// What a draw into a watched colour is to the snapshot: a write (the copy flag cleared), see-through (a copy point just
// before it), or neither (not counted).
enum class DrawRole : uint8_t
{
    Write,
    SeeThrough,
    Neither
};

// A draw into a watched colour: its PSO as registered (null: unknown, taken as a write), its blend / write state for
// this render target slot.
struct DrawFacts
{
    const PsoInfo* pso;
    bool blend, write;
};

DrawRole BlendState(const DrawFacts& d)   // blended draws see-through, the others writes
{
    return d.blend ? DrawRole::SeeThrough : d.write ? DrawRole::Write : DrawRole::Neither;
}

struct HookSet
{
    Target target;
    uint32_t flags;     // Flags (the header): what the set does; the bridge's reading of the game's inputs
    const char* name;   // the status line
    // A draw into the colour (null: BlendState). why: set when the game's logic decides otherwise than the blend state
    // (the trace, the status's counts).
    DrawRole (*draw)(const DrawFacts& d, const char*& why);
    bool adopt;        // RR's colour changes texture (a pool): render targets of its shape watched from their first use
    bool followCopy;   // RR's colour is a full copy of the target the frame is drawn into: that target watched with it
    // A copy point that follows a write in its list holds: later writes in that list do not move the snapshot (CD: a
    // compute pass over the colour after its water and fog).
    bool copyHolds = false;
    // The colour's contents when its first UAV pass of the frame begins (Pragmata: its emitters, drawn before the
    // lighting adds onto them) are taken out of the snapshot: the emitters go into the layer, kept as drawn.
    bool emissiveBase = false;
    // RE9: the snapshot = its merge of the diffuse and specular signals re-run on them as they were before their draws
    // (Re9State)
    bool re9Merge = false;
};

// Crimson Desert, DLSSD: the deep pool, the hologram, rain outdoors; no colour-before guide. The colour is lit by compute
// (UAV writes); everything after that goes in by draws: its water an opaque full-screen draw copying the finished water
// layer (refraction + reflection) onto the water pixels, then tile draws on the characters, fog and the hologram ring
// blended. So every draw into the colour is see-through: the snapshot is the colour after its last
// UAV / copy write before the water. A compute pass writes the colour again after the water and fog (it changes only the
// hologram emblem's pixels): a copy point that follows a write holds. RR's colour is a copy of the target the frame is
// drawn into.
DrawRole CrimsonDesertDraw(const DrawFacts& d, const char*& why)
{
    if (d.blend)
        return DrawRole::SeeThrough;
    if (!d.write)
        return DrawRole::Neither;
    why = "drawn without blending (Crimson Desert: every draw after the compute lighting is see-through)";
    return DrawRole::SeeThrough;
}
constexpr HookSet kCrimsonDesertDlssd { Target::Dlssd, kSnapshotBeforeTransparency,
                                        "Crimson Desert, DLSSD -- every draw into the colour is see-through, "
                                        "the first after the lighting holds",
                                        &CrimsonDesertDraw, false, true, true };

// Pragmata, DLSSD: its holograms, blended into the colour. Its wall signs are emitters drawn into the colour first,
// on their own; the lighting is then added on top by a UAV pass (no pixel is darker after it), so they
// are in every snapshot taken after the lighting: the colour as that UAV pass begins (the emitters) is taken out of the
// snapshot. RR's colour is often a new texture of the same shape (every frame in bursts): adoption.
constexpr HookSet kPragmataDlssd { Target::Dlssd, kSnapshotBeforeTransparency,
                                   "Pragmata, DLSSD -- blended draws, the emitters drawn before the lighting taken out",
                                   nullptr, true, false, false, true };

// Resident Evil Requiem, DLSSD: its rain is drawn without blending (the draw does its own blend / refraction), so it
// tests depth without writing it. Those draws (not EQUAL: re-shading opaque surfaces) are see-through; draws writing
// depth (opaque geometry) are not writes, so geometry drawn after the effects does not move the snapshot behind them.
// That rule only places the copy point the merge re-run falls back to (Re9State): RR's colour is the diffuse signal,
// merged in place with the specular by a compute pass before RR.
DrawRole Re9Draw(const DrawFacts& d, const char*& why)
{
    if (d.blend)
        return DrawRole::SeeThrough;
    if (!d.write)
        return DrawRole::Neither;
    if (d.pso == nullptr || (d.pso->depth & 3) != 3)
        return DrawRole::Write;   // an unknown PSO, or no depth test
    if ((d.pso->depth & 4) != 0)
    {
        why = "writes depth (opaque geometry): not a write in RE9";
        return DrawRole::Neither;
    }
    const uint8_t f = d.pso->depthFunc;
    if (f == D3D12_COMPARISON_FUNC_EQUAL || f == D3D12_COMPARISON_FUNC_NEVER || f == D3D12_COMPARISON_FUNC_ALWAYS)
        return DrawRole::Write;
    why = "tests depth without writing it (RE9: see-through)";
    return DrawRole::SeeThrough;
}
// RE9's specular signal (Re9State), once its lighting is done: depth-tested draws into it that do not write depth
// (blended or not: its rain does its own blending) are see-through, its capture goes just before the first. Draws without
// a depth test (the characters' diffuse / subsurface integrated in as a full-screen pass), draws writing depth or testing
// EQUAL / NEVER / ALWAYS, and unknown PSOs belong to the scene.
bool Re9SpecSeeThrough(const PsoInfo& p)
{
    if (p.compute || (p.depth & 3) != 3 || (p.depth & 4) != 0)
        return false;
    const uint8_t f = p.depthFunc;
    return f != D3D12_COMPARISON_FUNC_EQUAL && f != D3D12_COMPARISON_FUNC_NEVER && f != D3D12_COMPARISON_FUNC_ALWAYS;
}
constexpr HookSet kRe9Dlssd { Target::Dlssd, kSnapshotBeforeTransparency,
                              "RE9, DLSSD -- the merge re-run on the diffuse / specular captures, the specular's at its "
                              "first see-through draw after its lighting (else: draws testing depth without writing it "
                              "are see-through)",
                              &Re9Draw, false, false, false, false, true };

// Cyberpunk 2077, DLSSD: it sends its particle / fog layer itself (ColorBeforeParticles, blended over the result).
// Nothing to detect.
constexpr HookSet kCyberpunkDlssd { Target::Dlssd, 0, "Cyberpunk 2077, DLSSD -- blended draws", nullptr, false, false };

#ifdef MLDN_CAPTURE
// Capture builds: a game not in the table, the hooks turned on by hand (to write its set from): blended draws, adoption,
// the copy source followed.
constexpr HookSet kOtherDlssd { Target::Dlssd, 0, "no hook set for this game, DLSSD -- blended draws", nullptr, true,
                                true };
#endif

// ---- The table. Exe names lowercase; every field but exes optional; sets: the game's hook sets, one per target.
struct Entry
{
    const wchar_t* exes[4];
    void (*onLoad)();   // on its own thread once OptiScaler has loaded
    void (*onExit)();   // at DLL_PROCESS_DETACH: short, non-blocking
    const HookSet* sets[2];
};

const Entry kTable[] = {
    { { L"crimsondesert.exe" }, nullptr, nullptr, { &kCrimsonDesertDlssd } },
    { { L"pragmata.exe" }, nullptr, nullptr, { &kPragmataDlssd } },
    { { L"re9.exe" }, nullptr, nullptr, { &kRe9Dlssd } },
    { { L"cyberpunk2077.exe" }, nullptr, nullptr, { &kCyberpunkDlssd } },
};

const Entry* Match()
{
    static const Entry* entry = []() -> const Entry* {
        std::wstring exe = Util::ExePath().filename().wstring();
        std::transform(exe.begin(), exe.end(), exe.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
        for (const Entry& e : kTable)
            for (const wchar_t* name : e.exes)
                if (name != nullptr && exe == name)
                    return &e;
        return nullptr;
    }();
    return entry;
}

// This game's hook set for a target (null: none).
const HookSet* SetFor(Target target)
{
    if (const Entry* e = Match())
        for (const HookSet* s : e->sets)
            if (s != nullptr && s->target == target)
                return s;
    return nullptr;
}

// The hook set guide detection runs for a target (null: none, nothing is hooked): the game's own, where it detects guides.
const HookSet* DetectingSet(Target target)
{
    const HookSet* s = SetFor(target);
    if (s != nullptr && (s->flags & kSnapshotBeforeTransparency) != 0)
        return s;
#ifdef MLDN_CAPTURE
    // Capture builds: any other game too once the setting is given as on (the ini, or the menu's box off and on again)
    if (Config::Instance()->MLDNAutoDetectGuides.has_value())
        return s != nullptr ? s : &kOtherDlssd;
#endif
    return nullptr;
}

// ---- The snapshot (see the header). The GPU picks the copy: every candidate copy point is predicated on a 64-bit flag
// per watched colour (skipped once set); a write to the colour clears it (recorded at the write), a copy sets it; at
// RR's evaluate, a copy of the colour itself predicated the same way covers the frames where nothing was drawn on top,
// then every flag clears for the next frame. So the snapshot is the colour just before the first blended draw after
// its last write in GPU order, whichever threads recorded the lists in whichever order. Which draws count as
// see-through (the copy points), and the colour's other habits, come from the game's hook set (above).
//
// The lever (SnapshotSetting): read at device creation, where on puts the tracking hooks in (the lists' own vtables
// patched as they appear), then at every evaluate. Turned off while the game runs, the hooks stay in place but pass
// every call through: nothing is recorded into the game's lists, the denoiser gets no snapshot, the snapshot textures
// and flags go; on again, the colour is watched from the next evaluate. Only a restart takes the hooks out.
//
// Locks: one mutex for the state; no D3D object is released while it is held (a final release reaches
// OnObjectRelease, which takes it) and nothing is created under it. Commands are recorded under it (on the
// thread recording that list).
constexpr D3D12_RESOURCE_STATES kSrvState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
// Watched colours: a snapshot per texture RR was handed (games hand it textures from a pool), the one used longest ago
// replaced; a slot goes when its texture is released. Adoption: once RR's colour has been a new texture of the same
// shape again (Pragmata makes a new one often, every frame in bursts: each one's first frame had no snapshot), render
// targets of that shape are adopted as watched colours at their first barrier / bind in the frame, their snapshot
// texture from spares made at the evaluate (nothing is created under the lock) or snapshots retired long enough ago.
// Pragmata binds two or three other targets of the colour's shape before the colour: kSpares covers a frame's. On only
// while new colours come close together (kAdoptWindow), off after kAdoptMissesOff adoptions without the colour among
// them (RE9: one change at a scene load, then transient targets of the same shape adopted every frame, never the colour).
constexpr UINT kSlots = 8;
constexpr size_t kSpares = 4;   // twice as many with an emissive base (HookSet::emissiveBase): an adopted slot takes two
constexpr uint64_t kAdoptWindow = 120;
constexpr uint64_t kAdoptMissesOff = 128;
constexpr UINT64 kFlagStride = 8;   // predication reads 64 bits at an 8-byte aligned offset
// The flag buffer: per slot the copy flag at slot * 8, then per slot the emissive base's (HookSet::emissiveBase),
// then RE9's (a capture of its specular ran).
constexpr UINT kBaseFlag0 = kSlots;
constexpr UINT kRe9SpecFlag = 2 * kSlots;
constexpr UINT kFlags = 2 * kSlots + 1;
constexpr UINT64 kFlagBytes = kFlags * kFlagStride;
constexpr UINT64 kConstOne = kFlagBytes;   // the constants buffer: zeros for every flag, then a 64-bit 1

// A list's events on one watched colour since its start: a write cleared the flag here; a copy point was recorded
// here (blended draws after it need no other until the next write).
enum class Run : uint8_t
{
    Start,
    Wrote,
    Copied
};

// A compute call recorded into a list (Dispatch, or ExecuteIndirect under a compute PSO), for a hook set re-issuing it.
struct ComputeCall
{
    ID3D12PipelineState* pso = nullptr;   // null: none
    bool indirect = false;
    UINT x = 0, y = 0, z = 0;
    ID3D12CommandSignature* signature = nullptr;
    UINT maxCount = 0;
    ID3D12Resource* args = nullptr;
    UINT64 argsOffset = 0;
    ID3D12Resource* count = nullptr;
    UINT64 countOffset = 0;
};

struct ListState
{
    ID3D12PipelineState* pso = nullptr;
    ID3D12Resource* rts[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
    UINT rtCount = 0;
    bool renderPass = false;
    uint32_t draws = 0;
    ID3D12Resource* predBuffer = nullptr;   // the game's own predication (restored after ours)
    UINT64 predOffset = 0;
    D3D12_PREDICATION_OP predOp = D3D12_PREDICATION_OP_EQUAL_ZERO;
    Run run[kSlots] {};   // Run::Start
    bool resetPending[kSlots] {};   // a write inside a render pass: its flag clear waits for the pass's end
    bool held[kSlots] {};   // HookSet::copyHolds: this list's copy point followed a write in it (later writes keep it)
    std::vector<std::string> markers;   // trace only
    // diagnostics: PSO binds seen since the list's start, its draws into a watched colour by PSO kind
    uint32_t setPso = 0, setPso1 = 0, setProgram = 0;
    uint32_t colourDraws[5] {};   // PsoKind
    ComputeCall compute;   // the last compute call in this list (hook sets re-issuing one)
    bool computePending = false;   // that call just recorded: AfterCompute next
    // RE9: its specular / the specular's copy: their states as last transitioned in this list (the copy's from the copy
    // itself on: re9Copy, this frame's)
    D3D12_RESOURCE_STATES re9SpecState = D3D12_RESOURCE_STATE_COMMON, re9CopyState = D3D12_RESOURCE_STATE_COMMON;
    bool re9SpecKnown = false, re9CopyKnown = false;
    ID3D12Resource* re9Copy = nullptr;
    // RE9: RR's colour's UAV window in this list -- the merge's when RR's motion vectors are in UAV with it (Re9State), or
    // when it opened after this frame's copy of the specular was seen here; its compute calls, those re-run, those before
    // it was known to be the merge's, a failed one (no more then); the textures that went into UAV since it opened (still
    // there); the last merge window closed here since the last evaluate: 1 re-run whole, -1 not, 0 none
    bool re9Window = false, re9MergeWindow = false, re9RunFailed = false;
    uint32_t re9Calls = 0, re9Runs = 0, re9Early = 0;
    uint32_t re9Guides = 0;   // RR's guides in UAV in this list (bits: Re9State::guides)
    ID3D12Resource* re9Drawn = nullptr;   // the last texture of RR's colour's shape to leave the render-target state here
    D3D12_RESOURCE_DESC re9DrawnDesc {};
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_DESC>> re9Uavs;
    int re9Outcome = 0;
    bool re9SpecTaken = false;   // a capture point of the specular recorded here since its last UAV pass's end here
};

// What a draw's bound pipeline is, as far as the hooks know.
enum PsoKind : uint8_t
{
    kNullPso,       // no SetPipelineState seen in this list
    kStateObject,   // SetPipelineState1 / SetProgram (a state object: blend state not read)
    kUnknownPso,    // bound but never registered (created on a path not hooked, or its stream not parsed)
    kBlendedPso,
    kOpaquePso,
};
const char* const kPsoKindName[] = { "null PSO", "state object", "unknown PSO", "blended", "opaque" };
ID3D12PipelineState* const kStateObjectPso = reinterpret_cast<ID3D12PipelineState*>(uintptr_t(1));

// Diagnostics (the log every so often, the status line, the trace)
struct Counters
{
    std::atomic<uint32_t> graphics { 0 }, compute { 0 }, stream { 0 }, streamFallback { 0 }, streamFailed { 0 },
        library { 0 }, setPso { 0 }, setPsoVt { 0 }, setPso1 { 0 }, setProgram { 0 }, listCreate { 0 }, drawVt { 0 },
        streamCompute { 0 };
} gCount;

// The lists' own vtables. With the 1.618 runtime, AMD's driver moves each command list, at its first Close / Reset, onto
// a vtable of its own inside the list object (list + 0x588 in 26.11) whose draws and binds go straight to the driver,
// past the runtime functions the tracking hooks sit on (ResourceBarrier, OMSetRenderTargets, ExecuteIndirect and the
// copies stay the runtime's). So the entries this rule needs, in every list vtable that lives in private memory and
// points them outside the runtime, lead to the functions below first, the originals kept per vtable (a lock-free table:
// one lookup per call). Checked after every Reset and on the calls that still reach the runtime hooks.
enum VtFn : int
{
    kVtDrawInstanced,
    kVtDrawIndexed,
    kVtSetPso,
    kVtSetPso1,
    kVtDispatchMesh,
    kVtSetProgram,
    kVtFns
};
constexpr int kVtSlot[kVtFns] = { 12, 13, 25, 75, 79, 84 };
constexpr const char* kVtName[kVtFns] = { "DrawInstanced",     "DrawIndexedInstanced", "SetPipelineState",
                                          "SetPipelineState1", "DispatchMesh",         "SetProgram" };
constexpr int kSetPsoSlot = 25;
constexpr int kVtSpan = 86;   // the entries of a list vtable (ID3D12GraphicsCommandList10)
struct VtOriginals
{
    void* fn[kVtFns] {};   // null: the runtime's entry, left alone
};
constexpr size_t kVtCap = size_t(1) << 14;
struct VtEntry
{
    std::atomic<void**> key { nullptr };   // written last (release); never removed
    std::atomic<VtOriginals*> originals { nullptr };
};
VtEntry gVtTable[kVtCap];
std::atomic<uint32_t> gVtUsed { 0 }, gVtPatched { 0 }, gVtRepatched { 0 }, gVtFull { 0 };
std::atomic<void*> gVtLast[kVtFns] {};   // the last original seen per entry (a lookup that misses falls back to it)
std::atomic<void**> gVtSkipped[64] {};   // vtables left alone (not in private writable memory)
std::atomic<int> gVtSkippedCount { 0 };
std::mutex gVtMutex;   // patching (the lookups take no lock)
uintptr_t gRuntimeBase = 0, gRuntimeEnd = 0;   // the runtime module (D3D12Core): its entries are the hooks' already
void* gTrackedSetPso = nullptr;   // the function the tracking hook is on (from OptiScaler's own list; the log)
thread_local bool tInVtCall = false;   // inside an original called from one of ours: nothing further is counted

size_t VtHash(void** vt)
{
    uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(vt)) >> 3;
    x ^= x >> 29;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 32;
    return size_t(x) & (kVtCap - 1);
}

VtEntry* FindVt(void** vt)   // the entry of a vtable patched before (lock-free), else null
{
    size_t i = VtHash(vt);
    for (size_t n = 0; n < kVtCap; ++n, i = (i + 1) & (kVtCap - 1))
    {
        void** k = gVtTable[i].key.load(std::memory_order_acquire);
        if (k == vt)
            return &gVtTable[i];
        if (k == nullptr)
            return nullptr;
    }
    return nullptr;
}

template <class Fn>
Fn Original(ID3D12GraphicsCommandList* list, VtFn f)
{
    const VtEntry* e = FindVt(*reinterpret_cast<void***>(list));
    const VtOriginals* o = e != nullptr ? e->originals.load(std::memory_order_acquire) : nullptr;
    void* fn = o != nullptr ? o->fn[f] : nullptr;
    if (fn == nullptr)
        fn = gVtLast[f].load(std::memory_order_acquire);
    return reinterpret_cast<Fn>(fn);
}

bool InRuntime(const void* p)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= gRuntimeBase && a < gRuntimeEnd;
}

bool ModuleRange(const void* p, uintptr_t& base, uintptr_t& end)
{
    HMODULE m = nullptr;
    if (p == nullptr ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(p), &m) ||
        m == nullptr)
        return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(m) + dos->e_lfanew);
    base = reinterpret_cast<uintptr_t>(m);
    end = base + nt->OptionalHeader.SizeOfImage;
    return true;
}

bool Writable(void** vt)   // committed private read-write memory holding the whole vtable
{
    MEMORY_BASIC_INFORMATION mbi {};
    if (VirtualQuery(vt, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
        (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0 || (mbi.Protect & PAGE_GUARD) != 0)
        return false;
    return reinterpret_cast<const char*>(vt + kVtSpan) <= static_cast<const char*>(mbi.BaseAddress) + mbi.RegionSize;
}
std::unordered_map<uint32_t, uint32_t> gStreamFailTypes;   // under gMutex: the subobject type the walk stopped at

struct Slot
{
    ID3D12Resource* colour = nullptr;   // the game's texture: compared, never dereferenced
    ComPtr<ID3D12Resource> snap;
    D3D12_RESOURCE_DESC desc {};
    uint64_t lastUsed = 0;
    // A colour filled by a full copy (CD: CopyResource from the target the frame is drawn into): that source is watched
    // too, from the frame after the copy was seen, and the copy into the colour is then a transfer, not a write.
    ID3D12Resource* source = nullptr;
    D3D12_RESOURCE_DESC sourceDesc {};
    ID3D12Resource* pendingSource = nullptr;   // the full copy seen this frame
    D3D12_RESOURCE_DESC pendingSourceDesc {};
    uint64_t adoptedAt = UINT64_MAX;   // the frame (evaluation count) it was adopted in
    ComPtr<ID3D12Resource> base;   // HookSet::emissiveBase: the colour as its first UAV pass of the frame began
};

struct FrameStats
{
    uint32_t copyPoints = 0, clears = 0, seeThrough = 0, writes = 0, unknownPso = 0, inRenderPass = 0, otherQueue = 0;
    uint32_t colourDraws[5] {};   // PsoKind
    uint32_t dispatches = 0, drawsUnderCompute = 0;   // ExecuteIndirect under a compute PSO; draws under one (registry wrong)
    std::string lastCopyPoint;
    uint32_t adopted = 0;   // render targets adopted this frame
    // the game's hook set deciding otherwise than the blend state: draws taken as see-through / not counted as writes
    uint32_t ruleSeeThrough = 0, ruleNotWrites = 0;
    uint32_t heldWrites = 0;     // writes after a holding copy point (HookSet::copyHolds)
    uint32_t baseCaptures = 0;   // the emissive base's capture points (HookSet::emissiveBase)
};
uint32_t gTraceDrawLines = 0;   // the trace's per-draw lines this frame (capped)

std::atomic<bool> gLive { false };       // the hooks are in place (device creation)
std::atomic<bool> gWatching { false };   // the setting on and a colour watched (the hooks' fast path)
std::atomic<int> gTrace { 0 };           // 0 idle, 1 requested (starts at the next evaluate), 2 recording
// The draws' fast path (no lock for draws into other targets): per list, whether its render targets include a watched
// colour, as of a generation (bumped at each evaluate: the watched set may change). Set by a draw that took the lock,
// dropped when the list's targets change; read with no lock (a list may move between threads while it records).
struct DrawFilter
{
    std::atomic<ID3D12GraphicsCommandList*> key { nullptr };   // never removed (a list at a known address reuses it)
    std::atomic<uint32_t> state { 0 };                         // generation << 1 | watched; 0: unknown
};
constexpr size_t kFilterCap = 4096;
DrawFilter gDrawFilter[kFilterCap];
std::atomic<uint32_t> gFilterUsed { 0 };
std::atomic<uint32_t> gWatchGen { 1 };
DrawFilter* FindFilter(ID3D12GraphicsCommandList* list, bool insert)   // insert: under gMutex only
{
    uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(list)) >> 4;
    x ^= x >> 29;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 32;
    size_t i = size_t(x) & (kFilterCap - 1);
    for (size_t n = 0; n < kFilterCap; ++n, i = (i + 1) & (kFilterCap - 1))
    {
        ID3D12GraphicsCommandList* k = gDrawFilter[i].key.load(std::memory_order_acquire);
        if (k == list)
            return &gDrawFilter[i];
        if (k == nullptr)
        {
            if (!insert || gFilterUsed.load(std::memory_order_relaxed) >= kFilterCap * 3 / 4)
                return nullptr;   // (full: those lists always take the lock)
            gFilterUsed.fetch_add(1, std::memory_order_relaxed);
            gDrawFilter[i].state.store(0, std::memory_order_relaxed);
            gDrawFilter[i].key.store(list, std::memory_order_release);
            return &gDrawFilter[i];
        }
    }
    return nullptr;
}
void ForgetDrawList(ID3D12GraphicsCommandList* list)
{
    if (DrawFilter* f = FindFilter(list, false); f != nullptr)
        f->state.store(0, std::memory_order_release);
}
// New colour textures (the log): distinct ones seen, how many, the evaluation of the last one.
std::unordered_set<ID3D12Resource*> gColoursSeen;   // under gMutex; compared, never dereferenced
uint32_t gNewColours = 0;
uint64_t gLastNewColour = 0;
RawBarrierFn gRawBarrier = nullptr;
RawPredicationFn gRawPredication = nullptr;
RawCopyFn gRawCopy = nullptr;   // the copy hook takes gMutex (trace): the module's own copies bypass it
#ifdef MLDN_CAPTURE
RawEnhancedBarrierFn gRawEnhancedBarrier = nullptr;   // the frame dump's
RawCopyRegionFn gRawCopyRegion = nullptr;
#endif
RawDispatchFn gRawDispatch = nullptr;   // re-issued compute calls (RE9's merge)
RawExecuteIndirectFn gRawExecuteIndirect = nullptr;
std::atomic<bool> gKeepCompute { false };   // the hook set re-issues compute calls: keep each list's last
size_t gSpareTarget = kSpares;   // the spares kept (SpareTarget of the evaluate's hook set)
std::mutex gMutex;
std::unordered_map<SIZE_T, ID3D12Resource*> gRtvs;   // RTV handle -> its resource
struct RtInfo
{
    UINT64 width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DESC desc {};   // the resource's own (RE9: Re9Shaped)
};
std::unordered_map<ID3D12Resource*, RtInfo> gRtInfo;   // read when its RTV was made (the trace's target list)

// The trace's view of every render target drawn into in the traced frame (CPU order)
struct TraceTarget
{
    uint32_t draws[5] {};   // PsoKind
    uint32_t firstSeq = 0, firstBlendSeq = 0;
    std::string firstBlendAt;
};
std::unordered_map<ID3D12Resource*, TraceTarget> gTraceTargets;
uint32_t gTraceSeq = 0;
std::unordered_map<ID3D12PipelineState*, PsoInfo> gPsos;
std::unordered_map<ID3D12GraphicsCommandList*, ListState> gLists;
Slot gSlots[kSlots];
ComPtr<ID3D12Resource> gFlag;     // kSlots 64-bit flags, COMMON between our command sequences
ComPtr<ID3D12Resource> gConsts;   // upload heap: the values the flags are copied from
const HookSet* gSet = nullptr;      // the game's hook set (DLSSD) as of the last evaluate; null while the lever is off
bool gAdopt = false;                // adoption on (RR's colour has changed texture, same shape)
std::atomic<bool> gShowSnapshot { false };   // debug: the colour replaced by the snapshot before the denoiser
D3D12_RESOURCE_DESC gAdoptDesc {};  // RR's colour's shape (the last evaluate's)
D3D12_RESOURCE_DESC gLastNewDesc {};   // the shape of the last new colour texture
std::vector<ComPtr<ID3D12Resource>> gSpares;   // snapshot textures of gAdoptDesc's shape, ready for adoption
uint64_t gAdoptions = 0, gAdoptHits = 0;       // adopted render targets; evaluates whose colour was adopted that frame
uint64_t gAdoptMisses = 0;                     // adoptions since the last evaluate whose colour was adopted in time
FrameStats gFrame;
std::vector<std::string> gTraceLines;
std::string gStatus = "Snapshot: no frame yet";
UINT gRtvIncrement = 0;
uint64_t gEvaluations = 0;
std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> gRetired;   // old snapshots, freed 8 evaluations later

#ifdef MLDN_CAPTURE
// ---- The frame dump (debug): textures of RR's colour's size copied into one readback buffer, each just before the
// barrier that ends its producer's work, from one evaluate to the next; written to files once the GPU is done with them.
constexpr UINT64 kDumpBytes = UINT64(768) << 20;
constexpr size_t kDumpMax = 160;          // copies at most
constexpr uint32_t kDumpPerTexture = 8;   // copies of one texture at most (the evaluate's own aside)
constexpr uint32_t kDumpPerColour = 32;   // of a watched colour / its copy source
struct DumpEntry
{
    uint32_t seq = 0;
    ID3D12GraphicsCommandList* list = nullptr;   // compared, never dereferenced
    uint32_t listGen = 0;                        // the list's recording (its submission is found by it)
    D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12Resource* res = nullptr;               // compared, never dereferenced
    D3D12_RESOURCE_DESC desc {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
    UINT rows = 0;
    UINT64 rowBytes = 0;
    std::string what, name, pso, markers;
};
struct DumpListState
{
    uint32_t gen = 0;
    bool pending = false;   // copies recorded since its last submission
};
struct DumpSubmit
{
    ID3D12GraphicsCommandList* list = nullptr;
    uint32_t gen = 0, order = 0, call = 0;
    D3D12_COMMAND_LIST_TYPE queue = D3D12_COMMAND_LIST_TYPE_DIRECT;
};
struct DumpJob
{
    ComPtr<ID3D12Resource> buffer;
    std::vector<DumpEntry> entries;
    std::vector<DumpSubmit> submits;
    std::string header;
    uint32_t skipped = 0;
};
std::atomic<int> gDump { 0 };   // 0 idle, 1 requested, 2 recording (one evaluate to the next), 3 waiting for the GPU, 4 writing
ComPtr<ID3D12Resource> gDumpBuf;
ComPtr<ID3D12Device> gDumpDevice;
std::vector<DumpEntry> gDumpEntries;
std::unordered_map<ID3D12Resource*, uint32_t> gDumpCount;
std::unordered_map<ID3D12GraphicsCommandList*, DumpListState> gDumpLists;
std::vector<DumpSubmit> gDumpSubmits;
uint32_t gDumpOrder = 0, gDumpCalls = 0, gDumpSeq = 0, gDumpSkipped = 0;
UINT64 gDumpUsed = 0, gDumpW = 0;
UINT gDumpH = 0;
uint64_t gDumpAt = 0;
std::string gDumpHeader, gDumpNote;
bool DumpRecording() { return gDump.load(std::memory_order_relaxed) == 2; }
#else
constexpr bool DumpRecording() { return false; }
#endif

// ---- RE9's merge re-run (kRe9Dlssd). RR's colour is RE9's diffuse signal (lit by compute; drawn into later). The
// specular signal (another texture of the colour's shape: the scene's accumulation) is lit by compute, gets the
// characters' diffuse / subsurface integrated in (a full-screen pass without a depth test), then fog, glass, hair, rain
// and forward translucents drawn into it. A compute pass (the merge) then writes RR's colour in place from the two, with
// RR's guides; in some scenes the specular is first copied whole into a transient texture the merge reads, in others the
// merge reads it directly. The snapshot = the merge run on the signals as they were before those draws: the diffuse at
// the end of its last UAV pass before the merge (a copy at each of its UAV -> other transitions; the last before the
// merge wins in GPU order); the specular at its first see-through draw (testing depth without writing it) after its UAV
// pass ended, in GPU order across lists (a gate: gRe9.go set at each UAV pass's end while no capture ran, each capture
// point predicated on it), else as the game copies it, or without a copy as the merge reads it (predicated on no capture
// having run). The merge's window = RR's colour's UAV window with RR's motion vectors in UAV too (the lighting's passes can
// write RR's albedos and normals with the colour, never its motion vectors; where the merge is not seen writing those: any
// of RR's guides), or opened in a list after this frame's copy of the specular was seen there; right after each of the
// game's compute calls in it (its bindings and arguments still the game's), the textures that went into UAV in the window,
// the specular and its copy (if any) are saved, the captures put in, the call issued again, RR's colour copied out
// (gRe9.out: the snapshot once the window closes), and everything restored. Learned one frame ahead: RR's guides (the last
// evaluate's); the specular (the source of the game's full copy into another texture of the colour's shape; without one the
// texture of that shape the see-through draws went into: Re9Learn). The specular's copy is found in its own frame, at the
// copy (a new texture every frame: the game's transient pool), and the saves are a pool matched by shape / format, not by
// texture. The outcome is that of the evaluate's own list (the merge's): the lists record in parallel, so the window closed
// last may be another list's. No re-run (learning, or something missing): the blended / depth rule's snapshot.
struct Re9Save
{
    D3D12_RESOURCE_DESC desc {};   // the game's texture's (matched by it)
    D3D12_RESOURCE_STATES rest = kSrvState;   // ours at rest (buffers: COMMON)
    ComPtr<ID3D12Resource> save;
    uint64_t wanted = 0;   // the evaluate it was last wanted at
};
struct Re9State
{
    ID3D12Resource* colour = nullptr;     // RR's colour (the diffuse), as of the last evaluate
    ID3D12Resource* guides[5] {};         // RR's guides the merge writes with it (kRe9Guides), as of the last evaluate
    ID3D12Resource* spec = nullptr;       // the specular signal (learned)
    D3D12_RESOURCE_DESC specDesc {};
    ID3D12Resource* specCopy = nullptr;   // this frame's copy of it (seen at the copy; cleared at each evaluate)
    D3D12_RESOURCE_DESC copyDesc {};      // the last copy's
    // the specular for the next frame: the source of this frame's full copy of the colour's shape; else the texture of
    // that shape (one mip: Re9Shaped) with the most blended / see-through draws this frame; else the one known, while the
    // merge's list has it; else the last to leave the render-target state in that list. (Never by that order alone: a mip
    // chain of the colour's size passes through the same list after it.)
    ID3D12Resource* pendingSpec = nullptr;
    bool pendingCopied = false;
    D3D12_RESOURCE_DESC pendingSpecDesc {}, pendingCopyDesc {};
    struct Drawn
    {
        ID3D12Resource* res = nullptr;
        D3D12_RESOURCE_DESC desc {};
        uint32_t draws = 0;
    };
    std::vector<Drawn> drawn;    // this frame's blended / see-through draws, per texture of the colour's shape
    uint32_t specDraws = 0;      // the last frame's into the specular (the status)
    uint32_t specChanges = 0;    // times another texture was taken for it
    ID3D12PipelineState* mergePso = nullptr;   // the last compute call's before the colour's last UAV window closed (log)
    ID3D12PipelineState* closePso = nullptr;   // this frame's
    bool closeMerge = false;   // it closed the merge's window (lists record in parallel: another may record after it)
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_DESC>> closeOutputs;   // that closing batch's UAV outputs
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_DESC>> outputs;        // the last frame's
    std::vector<D3D12_RESOURCE_DESC> windowDescs;   // the saves the last re-run wanted (by shape / format)
    ComPtr<ID3D12Resource> diffPre, specPre, out;   // the colour's shape, kSrvState at rest
    ComPtr<ID3D12Resource> go;                      // the specular capture's gate (a buffer, COMMON at rest)
    D3D12_RESOURCE_DESC desc {};
    std::vector<Re9Save> saves;   // a pool, one per wanted shape / format
    // this frame
    bool rerun = false;
    uint32_t diffCaptures = 0, specCaptures = 0, specCopyCaptures = 0;   // capture points recorded
    uint32_t windowCalls = 0, reruns = 0;   // compute calls in the merge's window; re-run
    uint32_t guideUavs = 0;   // RR's guides seen going into UAV (any list; the status: the window's key seen at all)
    bool mvWindow = false;    // RR's motion vectors were in UAV with RR's colour
    // across frames
    uint32_t mvMissing = 0;   // evaluates in a row without that (from kRe9MvMissing on any guide marks the window)
    uint32_t ran = 0, drops = 0;   // evaluates with the re-run; those without it right after one with it
    bool ranLast = false;          // the last evaluate had it
    std::string callNote;   // the last call re-run (the status)
    std::string note;       // why no re-run
};
Re9State gRe9;
const char* const kRe9Guides[] = { NVSDK_NGX_Parameter_DiffuseAlbedo, NVSDK_NGX_Parameter_SpecularAlbedo,
                                   NVSDK_NGX_Parameter_GBuffer_Normals, NVSDK_NGX_Parameter_GBuffer_Roughness,
                                   NVSDK_NGX_Parameter_MotionVectors };
static_assert(std::size(kRe9Guides) == std::extent_v<decltype(Re9State::guides)>);
constexpr UINT kRe9MotionGuide = 4;      // kRe9Guides' motion vectors
constexpr uint32_t kRe9MvMissing = 3;    // evaluates
constexpr uint64_t kRe9SaveKeep = 120;   // evaluates an unwanted save stays (a frame's window may differ from the next's)

// RR's guides (bits) that mark the merge's window: its motion vectors while the merge is seen writing them, else any.
uint32_t Re9Key()
{
    return gRe9.guides[kRe9MotionGuide] != nullptr && gRe9.mvMissing < kRe9MvMissing ? 1u << kRe9MotionGuide : ~0u;
}

// an NGX texture parameter, set as a D3D12 resource or as a plain pointer; null if absent
ID3D12Resource* NgxTexture(NVSDK_NGX_Parameter& params, const char* key)
{
    ID3D12Resource* r = nullptr;
    if (params.Get(key, &r) == NVSDK_NGX_Result_Success && r != nullptr)
        return r;
    void* v = nullptr;
    return params.Get(key, &v) == NVSDK_NGX_Result_Success ? static_cast<ID3D12Resource*>(v) : nullptr;
}

void Re9Reset()   // gMutex held: our textures retired (freed 8 evaluations later), the learned state dropped
{
    for (ComPtr<ID3D12Resource>* t : { std::addressof(gRe9.diffPre), std::addressof(gRe9.specPre), std::addressof(gRe9.out) })
        if (*t)
            gRetired.emplace_back(std::move(*t), gEvaluations);
    for (Re9Save& v : gRe9.saves)
        if (v.save)
            gRetired.emplace_back(std::move(v.save), gEvaluations);
    if (gRe9.go)
        gRetired.emplace_back(std::move(gRe9.go), gEvaluations);
    gRe9 = Re9State {};
}

// Two resources a full copy can go between (field by field: the struct's padding is not copied reliably).
bool CopyCompatible(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality;
}

// RE9: a render target that can be its specular: RR's colour's shape in full (one mip, one slice), not RR's colour.
const D3D12_RESOURCE_DESC* Re9Shaped(ID3D12Resource* r)
{
    if (r == nullptr || r == gRe9.colour || gRe9.desc.Width == 0)
        return nullptr;
    const auto info = gRtInfo.find(r);
    return info != gRtInfo.end() && CopyCompatible(info->second.desc, gRe9.desc) ? &info->second.desc : nullptr;
}

// A save for each desc (each save used once); out[i] null where none is left (its index in missing).
void Re9MatchSaves(const std::vector<D3D12_RESOURCE_DESC>& descs, std::vector<Re9Save*>& out,
                   std::vector<size_t>* missing = nullptr)
{
    std::vector<bool> used(gRe9.saves.size());
    out.assign(descs.size(), nullptr);
    for (size_t i = 0; i < descs.size(); ++i)
    {
        for (size_t j = 0; j < gRe9.saves.size() && out[i] == nullptr; ++j)
            if (!used[j] && gRe9.saves[j].save && CopyCompatible(gRe9.saves[j].desc, descs[i]))
                used[j] = true, out[i] = &gRe9.saves[j];
        if (out[i] == nullptr && missing != nullptr)
            missing->push_back(i);
    }
}

// The pool kept to one save per desc wanted in the last kRe9SaveKeep evaluates: the rest retired.
void Re9KeepSaves(const std::vector<D3D12_RESOURCE_DESC>& want)
{
    std::vector<Re9Save*> got;
    Re9MatchSaves(want, got);
    for (Re9Save* v : got)
        if (v != nullptr)
            v->wanted = gEvaluations;
    for (Re9Save& v : gRe9.saves)
        if (v.save && gEvaluations - v.wanted > kRe9SaveKeep)
            gRetired.emplace_back(std::move(v.save), gEvaluations);
    std::erase_if(gRe9.saves, [](const Re9Save& v) { return !v.save; });
}

int SlotOf(ID3D12Resource* r)   // the colour or its copy source
{
    if (r == nullptr)
        return -1;
    for (UINT i = 0; i < kSlots; ++i)
        if ((gSlots[i].colour == r || gSlots[i].source == r) && gSlots[i].snap)
            return int(i);
    return -1;
}

int ColourSlotOf(ID3D12Resource* r)   // the colour only
{
    if (r == nullptr)
        return -1;
    for (UINT i = 0; i < kSlots; ++i)
        if (gSlots[i].colour == r && gSlots[i].snap)
            return int(i);
    return -1;
}

// The colour while its copy source is watched: copies into it carry the source's content (not a write of their own)
bool CopyTarget(int k, ID3D12Resource* r) { return gSlots[k].source != nullptr && gSlots[k].colour == r; }

std::string Ptr(const void* p);
bool SameTexture(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b);
void TraceLine(ID3D12GraphicsCommandList* list, const std::string& text);

// Adoption (see kSpares): r, a resource being bound or transitioned now (alive) that no slot watches, gets a slot if it
// is a render target of RR's colour's shape. The slot: an empty one, else the one used longest ago, never this frame's
// adoptions nor the last colour. Returns the slot, or -1.
int Adopt(ID3D12GraphicsCommandList* list, ID3D12Resource* r, const char* where)
{
    if (!gAdopt || r == nullptr || gSpares.empty())
        return -1;
    auto info = gRtInfo.find(r);   // render targets only (cleared on release: no stale entry is read)
    if (info == gRtInfo.end() || info->second.width != gAdoptDesc.Width || info->second.height != gAdoptDesc.Height)
        return -1;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    if (!SameTexture(d, gAdoptDesc) || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 ||
        d.MipLevels != 1 || d.DepthOrArraySize != 1)
        return -1;
    int k = -1;
    for (UINT i = 0; i < kSlots; ++i)
    {
        if (!gSlots[i].snap)
        {
            k = int(i);
            break;
        }
        if (gSlots[i].lastUsed + 1 < gEvaluations && (k < 0 || gSlots[i].lastUsed < gSlots[k].lastUsed))
            k = int(i);
    }
    if (k < 0)
        return -1;
    Slot& sl = gSlots[k];
    if (sl.snap)
        gRetired.emplace_back(std::move(sl.snap), gEvaluations);
    if (sl.base)
        gRetired.emplace_back(std::move(sl.base), gEvaluations);
    sl = Slot {};
    sl.colour = r;
    sl.snap = std::move(gSpares.back());
    gSpares.pop_back();
    // the emissive base's texture too, so its capture runs in this frame (made at the evaluate it would miss every
    // adoption frame: the emitters in that frame's snapshot only, a flicker)
    if (gSet != nullptr && gSet->emissiveBase && !gSpares.empty())
    {
        sl.base = std::move(gSpares.back());
        gSpares.pop_back();
    }
    sl.desc = d;
    sl.lastUsed = gEvaluations;
    sl.adoptedAt = gEvaluations;
    ++gFrame.adopted;
    ++gAdoptMisses;
    if (gAdoptions++ < 20 || gAdoptions % 200 == 0)
        LOG_INFO("[MLDN] snapshot: render target {} has the colour's shape: watched from its first use ({}), slot {}; {} "
                 "adopted so far, {} of them the colour in their frame",
                 Ptr(r), where, k, gAdoptions, gAdoptHits);
    TraceLine(list, std::format("{}: render target {} has the colour's shape: watched from here (slot {})", where, Ptr(r), k));
    gWatchGen.fetch_add(1, std::memory_order_release);   // lists that bound it already: their draw filters lapse
    return k;
}

std::string Ptr(const void* p) { return std::format("{:X}", reinterpret_cast<uintptr_t>(p)); }

// "module+offset [first bytes]" of a code / data address (the vtable log)
std::string Where(const void* p, bool bytes)
{
    if (p == nullptr)
        return "null";
    HMODULE m = nullptr;
    std::string where = Ptr(p);
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(p), &m) &&
        m != nullptr)
    {
        wchar_t name[MAX_PATH] {};
        GetModuleFileNameW(m, name, MAX_PATH);
        where = std::format("{}+{:X}", wstring_to_string(std::filesystem::path(name).filename().wstring()),
                            reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m));
    }
    if (bytes)
    {
        where += " [";
        for (int i = 0; i < 8; ++i)
            where += std::format("{}{:02X}", i ? " " : "", static_cast<const unsigned char*>(p)[i]);
        where += "]";
    }
    return where;
}

std::string StateName(D3D12_RESOURCE_STATES s)
{
    static const std::pair<D3D12_RESOURCE_STATES, const char*> kNames[] = {
        { D3D12_RESOURCE_STATE_RENDER_TARGET, "RT" },
        { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "UAV" },
        { D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "SRV(np)" },
        { D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "SRV(ps)" },
        { D3D12_RESOURCE_STATE_COPY_DEST, "COPY_DST" },
        { D3D12_RESOURCE_STATE_COPY_SOURCE, "COPY_SRC" },
        { D3D12_RESOURCE_STATE_RESOLVE_DEST, "RESOLVE_DST" },
        { D3D12_RESOURCE_STATE_RESOLVE_SOURCE, "RESOLVE_SRC" },
    };
    if (s == D3D12_RESOURCE_STATE_COMMON)
        return "COMMON";
    std::string out;
    for (const auto& [bit, name] : kNames)
        if ((s & bit) != 0)
            out += (out.empty() ? "" : "|") + std::string(name);
    return out.empty() ? std::format("{:#x}", uint32_t(s)) : out;
}

void TraceLine(ID3D12GraphicsCommandList* list, const std::string& text)   // gMutex held
{
    if (gTrace.load(std::memory_order_relaxed) != 2)
        return;
    std::string line = std::format("[list {}] {}", Ptr(list), text);
    if (list != nullptr)
    {
        auto it = gLists.find(list);
        if (it != gLists.end() && !it->second.markers.empty())
        {
            line += "  | ";
            for (size_t i = 0; i < it->second.markers.size(); ++i)
                line += (i ? " / " : "") + it->second.markers[i];
        }
    }
    gTraceLines.push_back(std::move(line));
}

// ---- Command sequences (gMutex held; the flag goes back to COMMON after each, so no list relies on another's state)
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

void SetPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op)
{
    if (gRawPredication != nullptr)
        gRawPredication(list, buffer, offset, op);
    else
        list->SetPredication(buffer, offset, op);
}

// The copy flag of one slot set to value, or (slot < 0) every flag of the buffer cleared; the buffer already in
// COPY_DEST; the game's predication is off around it so the write always lands.
void WriteFlag(const ListState& s, ID3D12GraphicsCommandList* list, int slot, bool value)
{
    if (s.predBuffer != nullptr)
        SetPredication(list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    if (slot < 0)
        list->CopyBufferRegion(gFlag.Get(), 0, gConsts.Get(), 0, kFlagBytes);
    else
        list->CopyBufferRegion(gFlag.Get(), UINT64(slot) * kFlagStride, gConsts.Get(), value ? kConstOne : 0,
                               kFlagStride);
    if (s.predBuffer != nullptr)
        SetPredication(list, s.predBuffer, s.predOffset, s.predOp);
}

// A write: the slot's copy flag cleared.
void ClearFlag(const ListState& s, ID3D12GraphicsCommandList* list, int slot)
{
    D3D12_RESOURCE_BARRIER b = Transition(gFlag.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    gRawBarrier(list, 1, &b);
    WriteFlag(s, list, slot, false);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    gRawBarrier(list, 1, &b);
}

// The copy of the colour (in colourState here) into snap (one of ours, kSrvState at rest), skipped by the GPU when flag
// `slot` is set; then that flag set (when setFlag). PredicatedCopy: into the slot's snapshot, on its copy flag. A colour
// already in COPY_SOURCE stays as it is.
void PredicatedCopyTo(const ListState& s, ID3D12GraphicsCommandList* list, UINT slot, ID3D12Resource* snap,
                      ID3D12Resource* colour, D3D12_RESOURCE_STATES colourState, bool setFlag)
{
    D3D12_RESOURCE_BARRIER b[3] = {
        Transition(gFlag.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PREDICATION),
        Transition(snap, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST),
        Transition(colour, colourState, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    const UINT n = colourState == D3D12_RESOURCE_STATE_COPY_SOURCE ? 2 : 3;
    gRawBarrier(list, n, b);
    SetPredication(list, gFlag.Get(), UINT64(slot) * kFlagStride, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    if (gRawCopy != nullptr)
        gRawCopy(list, snap, colour);
    else
        list->CopyResource(snap, colour);
    SetPredication(list, s.predBuffer, s.predOffset, s.predOp);   // the game's (none = off)
    b[0] = Transition(gFlag.Get(), D3D12_RESOURCE_STATE_PREDICATION,
                      setFlag ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    std::swap(b[2].Transition.StateBefore, b[2].Transition.StateAfter);
    gRawBarrier(list, n, b);
    if (setFlag)
    {
        WriteFlag(s, list, int(slot), true);
        b[0] = Transition(gFlag.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        gRawBarrier(list, 1, b);
    }
}

void PredicatedCopy(const ListState& s, ID3D12GraphicsCommandList* list, UINT slot, ID3D12Resource* colour,
                    D3D12_RESOURCE_STATES colourState, bool setFlag)
{
    PredicatedCopyTo(s, list, slot, gSlots[slot].snap.Get(), colour, colourState, setFlag);
}

void PredicationOff(const ListState& s, ID3D12GraphicsCommandList* list)
{
    if (s.predBuffer != nullptr)
        SetPredication(list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
}

void PredicationBack(const ListState& s, ID3D12GraphicsCommandList* list)
{
    if (s.predBuffer != nullptr)
        SetPredication(list, s.predBuffer, s.predOffset, s.predOp);
}

bool CanRecord(ID3D12GraphicsCommandList* list)
{
    return gRawBarrier != nullptr && gFlag && gConsts && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
}

void RawCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src)
{
    if (gRawCopy != nullptr)
        gRawCopy(list, dst, src);
    else
        list->CopyResource(dst, src);
}

// RE9: src (in srcState now) copied into dst (ours, kSrvState at rest), the game's predication off around it.
void Re9Copy(const ListState& s, ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src,
             D3D12_RESOURCE_STATES srcState)
{
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(dst, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    gRawBarrier(list, 2, b);
    PredicationOff(s, list);
    RawCopy(list, dst, src);
    PredicationBack(s, list);
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    gRawBarrier(list, 2, b);
}

// RE9's specular capture gate (Re9State): gRe9.go is 1 from the end of the specular's UAV pass (its lighting, while no
// capture ran) to its next capture point; the capture flag (kRe9SpecFlag) is 1 once one ran. Both are cleared at each
// evaluate; a flag write cannot be predicated on its own buffer, hence two buffers. The specular's UAV pass ends here:
// go = 1 unless a capture ran.
void Re9Lit(const ListState& s, ID3D12GraphicsCommandList* list)
{
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(gFlag.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PREDICATION),
        Transition(gRe9.go.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    gRawBarrier(list, 2, b);
    SetPredication(list, gFlag.Get(), UINT64(kRe9SpecFlag) * kFlagStride, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    list->CopyBufferRegion(gRe9.go.Get(), 0, gConsts.Get(), kConstOne, kFlagStride);
    SetPredication(list, s.predBuffer, s.predOffset, s.predOp);   // the game's (none = off)
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    gRawBarrier(list, 2, b);
}

// A capture point of the specular (in `state` now): copied into gRe9.specPre and the capture flag set where go is 1;
// then go = 0 (the next capture point waits for the next UAV pass's end, and is skipped once a capture ran).
void Re9SpecCapture(const ListState& s, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state)
{
    constexpr D3D12_RESOURCE_STATES C = D3D12_RESOURCE_STATE_COMMON, CD = D3D12_RESOURCE_STATE_COPY_DEST,
                                    CS = D3D12_RESOURCE_STATE_COPY_SOURCE, PRED = D3D12_RESOURCE_STATE_PREDICATION;
    ID3D12Resource* go = gRe9.go.Get();
    D3D12_RESOURCE_BARRIER b[4] = {
        Transition(go, C, PRED),
        Transition(gFlag.Get(), C, CD),
        Transition(gRe9.specPre.Get(), kSrvState, CD),
        Transition(gRe9.spec, state, CS),
    };
    const UINT n = state == CS ? 3 : 4;
    gRawBarrier(list, n, b);
    SetPredication(list, go, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);   // skipped where go is 0
    RawCopy(list, gRe9.specPre.Get(), gRe9.spec);
    list->CopyBufferRegion(gFlag.Get(), UINT64(kRe9SpecFlag) * kFlagStride, gConsts.Get(), kConstOne, kFlagStride);
    SetPredication(list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    b[0] = Transition(go, PRED, CD);
    for (UINT i = 1; i < 4; ++i)
        std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    gRawBarrier(list, n, b);
    list->CopyBufferRegion(go, 0, gConsts.Get(), 0, kFlagStride);
    b[0] = Transition(go, CD, C);
    gRawBarrier(list, 1, b);
    SetPredication(list, s.predBuffer, s.predOffset, s.predOp);   // the game's (none = off)
}

// RE9's merge re-run (Re9State), recorded right after one of the game's compute calls in the merge's window, its
// bindings and arguments still exactly the game's: the textures that went into UAV in the window (RR's colour among
// them), the specular and its copy (if the game made one) saved; the captures put in (into RR's colour the diffuse
// capture at the window's first call, the last re-run's result after it; the specular capture into the specular and its
// copy); the call issued again; RR's colour copied out (gRe9.out); everything restored as the game's call left it. False
// (gRe9.note says why) when something is missing: nothing recorded then.
bool Re9Run(const ListState& s, ID3D12GraphicsCommandList* list)
{
    struct Item
    {
        ID3D12Resource* res;
        D3D12_RESOURCE_DESC desc;
        D3D12_RESOURCE_STATES state;   // the game's now
        int role;                      // 0 a texture of the window, 1 RR's colour, 2 the specular / its copy
        const Re9Save* save = nullptr;
    };
    constexpr D3D12_RESOURCE_STATES CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST,
                                    UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const bool copied = gRe9.specCopy != nullptr;   // the merge reads the specular's copy, else the specular itself
    if (!s.re9SpecKnown || (copied && (!s.re9CopyKnown || s.re9Copy != gRe9.specCopy)))
    {
        gRe9.note = copied ? "the specular's / its copy's state not seen in the merge's list"
                           : "the specular's state not seen in the merge's list";
        return false;
    }
    const ComputeCall& call = s.compute;
    if (call.indirect ? gRawExecuteIndirect == nullptr : gRawDispatch == nullptr)
    {
        gRe9.note = "no raw compute call to re-issue it with";
        return false;
    }
    std::vector<Item> items;
    bool colourIn = false;
    for (const auto& [r, rd] : s.re9Uavs)
        if (r != gRe9.spec && r != gRe9.specCopy)
        {
            items.push_back({ r, rd, UAV, r == gRe9.colour ? 1 : 0 });
            colourIn = colourIn || r == gRe9.colour;
        }
    if (!colourIn)
    {
        gRe9.note = "RR's colour not among the textures that went into UAV in the merge's window";
        return false;
    }
    items.push_back({ gRe9.spec, gRe9.specDesc, s.re9SpecState, 2 });
    if (copied)
        items.push_back({ gRe9.specCopy, gRe9.copyDesc, s.re9CopyState, 2 });
    std::vector<D3D12_RESOURCE_DESC> descs;
    for (const Item& i : items)
        descs.push_back(i.desc);
    gRe9.windowDescs = descs;   // the saves the evaluate keeps
    if (!copied)
        gRe9.windowDescs.push_back(gRe9.specDesc);   // a copy's too: the frame the game starts copying needs it at once
    std::vector<Re9Save*> saves;
    std::vector<size_t> missing;
    Re9MatchSaves(descs, saves, &missing);
    if (!missing.empty())
    {
        const Item& m = items[missing[0]];
        gRe9.note = std::format("no save of {}'s shape / format yet (made at the next evaluate)",
                                m.res == gRe9.spec       ? std::string("the specular")
                                : m.res == gRe9.specCopy ? std::string("the specular's copy")
                                                         : "texture " + Ptr(m.res));
        return false;
    }
    for (size_t i = 0; i < items.size(); ++i)
        items[i].save = saves[i];
    ID3D12Resource* colour = gRe9.colour;
    ID3D12Resource* in = s.re9Runs == 0 ? gRe9.diffPre.Get() : gRe9.out.Get();   // RR's colour on the captures so far
    ID3D12Resource* spec = gRe9.specPre.Get();
    std::vector<D3D12_RESOURCE_BARRIER> b;
    const auto T = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from != to)
            b.push_back(Transition(r, from, to));
    };
    const auto uav = [&]() {   // every UAV access before it against every one after (the call's writes outside the items)
        D3D12_RESOURCE_BARRIER u {};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.push_back(u);
    };
    const auto flush = [&]() {
        if (!b.empty())
            gRawBarrier(list, UINT(b.size()), b.data());
        b.clear();
    };
    // 1. everything saved (these barriers wait for the game's call)
    for (const Item& i : items)
        T(i.res, i.state, CS), T(i.save->save.Get(), i.save->rest, CD);
    flush();
    PredicationOff(s, list);
    for (const Item& i : items)
        RawCopy(list, i.save->save.Get(), i.res);
    // 2. the captures in
    for (const Item& i : items)
        T(i.res, CS, i.role == 0 ? UAV : CD);
    T(in, kSrvState, CS), T(spec, kSrvState, CS);
    flush();
    RawCopy(list, colour, in);
    RawCopy(list, gRe9.spec, spec);
    if (copied)
        RawCopy(list, gRe9.specCopy, spec);
    for (const Item& i : items)
        if (i.role != 0)
            T(i.res, CD, i.role == 1 ? UAV : i.state);
    T(in, CS, kSrvState), T(spec, CS, kSrvState);
    uav();
    flush();
    // 3. the call again, under the game's predication
    PredicationBack(s, list);
    if (call.indirect)
        gRawExecuteIndirect(list, call.signature, call.maxCount, call.args, call.argsOffset, call.count,
                            call.countOffset);
    else
        gRawDispatch(list, call.x, call.y, call.z);
    PredicationOff(s, list);
    // 4. RR's colour on the captures -> gRe9.out; 5. everything back as the game's call left it
    for (const Item& i : items)
        T(i.res, i.role == 2 ? i.state : UAV, i.role == 1 ? CS : CD), T(i.save->save.Get(), CD, CS);
    T(gRe9.out.Get(), kSrvState, CD);
    uav();
    flush();
    RawCopy(list, gRe9.out.Get(), colour);
    T(colour, CS, CD), T(gRe9.out.Get(), CD, kSrvState);
    flush();
    for (const Item& i : items)
        RawCopy(list, i.res, i.save->save.Get());
    for (const Item& i : items)
        T(i.res, CD, i.state), T(i.save->save.Get(), CS, i.save->rest);
    flush();
    PredicationBack(s, list);
    return true;
}

// Without a copy the merge reads the specular itself: captured at its first call where no capture ran this frame (nothing
// see-through drawn; GPU order), in place of the capture at the game's copy (OnCopy). The merge only reads it.
void Re9FallbackCapture(const ListState& s, ID3D12GraphicsCommandList* list)
{
    if (gRe9.specCopy != nullptr || s.re9Runs > 0 || !s.re9SpecKnown)
        return;
    PredicatedCopyTo(s, list, kRe9SpecFlag, gRe9.specPre.Get(), gRe9.spec, s.re9SpecState, false);
    ++gRe9.specCopyCaptures;
}

std::string CallText(const ComputeCall& c)
{
    return c.indirect ? std::format("ExecuteIndirect (at most {} command{}, arguments {} +{}{})", c.maxCount,
                                    c.maxCount == 1 ? "" : "s", Ptr(c.args), c.argsOffset,
                                    c.count != nullptr ? ", a count buffer" : "")
                      : std::format("Dispatch {} x {} x {}", c.x, c.y, c.z);
}

// The specular for the next frame (Re9State::pendingSpec), at the evaluate.
void Re9Learn()
{
    const Re9State::Drawn* best = nullptr;
    for (const Re9State::Drawn& o : gRe9.drawn)
        if (best == nullptr || o.draws > best->draws || (o.draws == best->draws && o.res == gRe9.spec))
            best = &o;
    const char* how = gRe9.pendingCopied ? "copied whole into a texture of the colour's shape"
                                         : "the last of its shape drawn into before the merge, no see-through draws";
    if (!gRe9.pendingCopied && best != nullptr)
    {
        gRe9.pendingSpec = best->res;
        gRe9.pendingSpecDesc = gRe9.pendingCopyDesc = best->desc;
        how = "the see-through draws' target, no copy of it";
    }
    if (gRe9.pendingSpec != nullptr)
    {
        if (gRe9.pendingSpec != gRe9.spec && ++gRe9.specChanges <= 100)
            LOG_INFO("[MLDN] snapshot (RE9): the specular {} ({}){}", Ptr(gRe9.pendingSpec), how,
                     gRe9.specChanges == 100 ? "; further changes only counted" : "");
        gRe9.spec = gRe9.pendingSpec;
        gRe9.specDesc = gRe9.pendingSpecDesc;
        gRe9.copyDesc = gRe9.pendingCopyDesc;
    }
    gRe9.specDraws = 0;
    for (const Re9State::Drawn& o : gRe9.drawn)
        if (o.res == gRe9.spec)
            gRe9.specDraws = o.draws;
    gRe9.drawn.clear();
}

// RE9's barriers (gMutex held, the hook set's re9Merge on): the specular's UAV pass's end (the capture gate opens, a
// capture point allowed in this list again); RR's colour's UAV windows -- the merge's has RR's guides (Re9Key) in UAV with
// it, or opens after this frame's copy of the specular was seen in this list (its calls re-run, AfterCompute), the others'
// ends capture the diffuse; the specular / its copy's states, RR's guides in UAV and the window's UAV textures kept per
// list.
void Re9Barrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (gRe9.colour == nullptr || !CanRecord(list))
        return;
    constexpr D3D12_RESOURCE_STATES UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ListState& s = gLists[list];
    bool opening = false, closing = false;
    D3D12_RESOURCE_STATES colourBefore = UAV;
    for (UINT i = 0; i < count; ++i)
    {
        const D3D12_RESOURCE_BARRIER& b = barriers[i];
        if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY))
            continue;
        ID3D12Resource* r = b.Transition.pResource;
        const D3D12_RESOURCE_STATES before = b.Transition.StateBefore, after = b.Transition.StateAfter;
        if (r == gRe9.colour && (before & UAV) && !(after & UAV))
            closing = true, colourBefore = before;
        else if (r == gRe9.colour && !(before & UAV) && (after & UAV))
            opening = true;
        else if (r == gRe9.spec && (before & UAV) && !(after & UAV))
        {
            s.re9SpecTaken = false;
            if (gRe9.go)
            {
                Re9Lit(s, list);
                TraceLine(list, std::format("RE9: the specular {}'s UAV pass done: its next see-through draw (GPU order) "
                                            "a capture point unless one ran",
                                            Ptr(r)));
            }
        }
    }
    if (closing)
    {
        std::vector<ID3D12Resource*> outputs;   // (each once)
        const bool learn = s.re9MergeWindow || !gRe9.closeMerge;   // the merge's batch kept over the others
        if (learn)
            gRe9.closeOutputs.clear();
        for (UINT i = 0; learn && i < count; ++i)
        {
            const D3D12_RESOURCE_BARRIER& b = barriers[i];
            ID3D12Resource* r = b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? b.UAV.pResource
                                : b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                                        (b.Transition.StateBefore & UAV) && !(b.Transition.StateAfter & UAV)
                                    ? b.Transition.pResource
                                    : nullptr;
            if (r == nullptr || std::find(outputs.begin(), outputs.end(), r) != outputs.end())
                continue;
            outputs.push_back(r);
            gRe9.closeOutputs.emplace_back(r, r->GetDesc());   // being transitioned now: alive
        }
        if (learn)
            gRe9.closePso = s.compute.pso, gRe9.closeMerge = s.re9MergeWindow;
        if (s.re9MergeWindow)
        {
            if (s.re9Calls > 0)
            {
                gRe9.rerun = s.re9Runs == s.re9Calls;
                s.re9Outcome = gRe9.rerun ? 1 : -1;
                TraceLine(list, gRe9.rerun ? std::format("RE9: the merge's window closes: its {} compute call{} re-run on "
                                                         "the captures",
                                                         s.re9Runs, s.re9Runs == 1 ? "" : "s")
                                           : std::format("RE9: the merge's window closes: {} of its {} compute calls re-run "
                                                         "-- no snapshot from it",
                                                         s.re9Runs, s.re9Calls));
            }
        }
        else if (gRe9.diffPre)
        {
            Re9Copy(s, list, gRe9.diffPre.Get(), gRe9.colour, colourBefore);
            ++gRe9.diffCaptures;
            TraceLine(list, std::format("RE9: RR's colour's UAV pass done (PSO {}): the diffuse CAPTURED",
                                        Ptr(s.compute.pso)));
        }
        s.re9Window = s.re9MergeWindow = false;
        s.re9Uavs.clear();
    }
    if (opening)
    {
        s.re9Window = true;
        s.re9MergeWindow = gRe9.specCopy != nullptr && s.re9CopyKnown && s.re9Copy == gRe9.specCopy;
        s.re9Uavs.clear();
        s.re9Calls = s.re9Runs = s.re9Early = 0;
        s.re9RunFailed = false;
        if (s.re9MergeWindow)
            TraceLine(list, "RE9: RR's colour into UAV after this frame's copy of the specular: the merge's window (each "
                            "compute call in it re-run on the captures)");
    }
    // the states after this batch (the game's barriers run after our commands): the specular / its copy; the textures
    // in UAV in the colour's window
    for (UINT i = 0; i < count; ++i)
    {
        const D3D12_RESOURCE_BARRIER& b = barriers[i];
        if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))
            continue;
        ID3D12Resource* r = b.Transition.pResource;
        const D3D12_RESOURCE_STATES before = b.Transition.StateBefore, after = b.Transition.StateAfter;
        if (r == gRe9.spec)
            s.re9SpecState = after, s.re9SpecKnown = true;
        else if (gRe9.specCopy != nullptr && r == gRe9.specCopy)
            s.re9CopyState = after, s.re9CopyKnown = true, s.re9Copy = gRe9.specCopy;
        if (r != nullptr && r != gRe9.colour && r != s.re9Drawn && (before & D3D12_RESOURCE_STATE_RENDER_TARGET) &&
            !(after & D3D12_RESOURCE_STATE_RENDER_TARGET))
            if (const D3D12_RESOURCE_DESC rd = r->GetDesc(); CopyCompatible(rd, gRe9.desc))   // being transitioned now: alive
                s.re9Drawn = r, s.re9DrawnDesc = rd;
        for (UINT g = 0; g < std::size(gRe9.guides); ++g)
            if (r != nullptr && r == gRe9.guides[g])
            {
                s.re9Guides = (after & UAV) ? s.re9Guides | 1u << g : s.re9Guides & ~(1u << g);
                if (((before & UAV) != 0) == ((after & UAV) != 0))
                    continue;
                gRe9.guideUavs += (after & UAV) ? 1 : 0;
                if (gTrace.load(std::memory_order_relaxed) == 2)
                    TraceLine(list, std::format("RE9: RR's guide {} ({}) {} UAV{}", Ptr(r), kRe9Guides[g],
                                                (after & UAV) ? "into" : "out of",
                                                s.re9Window ? " (RR's colour in UAV in this list)" : ""));
            }
        if (s.re9Window && r != nullptr && ((before & UAV) != 0) != ((after & UAV) != 0))
        {
            auto f = std::find_if(s.re9Uavs.begin(), s.re9Uavs.end(), [r](const auto& u) { return u.first == r; });
            if ((after & UAV) && f == s.re9Uavs.end())
                s.re9Uavs.emplace_back(r, r->GetDesc());   // being transitioned now: alive
            else if (!(after & UAV) && f != s.re9Uavs.end())
                s.re9Uavs.erase(f);
        }
    }
    // RR's guides in UAV with its colour (Re9Key): the merge's window (known before its first compute call, or its earlier
    // calls would be missing from the re-run)
    const bool motion = (s.re9Guides >> kRe9MotionGuide & 1u) != 0;
    gRe9.mvWindow = gRe9.mvWindow || (s.re9Window && motion);
    if (s.re9Window && !s.re9MergeWindow && (s.re9Guides & Re9Key()) != 0 && s.re9Early == 0)
    {
        s.re9MergeWindow = true;
        TraceLine(list, std::format("RE9: RR's colour and {} of its guides ({}) in UAV: the merge's window (each compute "
                                    "call in it re-run on the captures){}",
                                    std::popcount(s.re9Guides), motion ? "its motion vectors too" : "not its motion vectors",
                                    gRe9.specCopy != nullptr ? "" : "; no copy of the specular this frame"));
    }
    // no copy this frame and the specular known not in this list: the last texture of its shape to leave the render-target
    // state here (for the next frame, where no texture had see-through draws: Re9Learn)
    if (s.re9MergeWindow && s.re9Calls == 0 && gRe9.pendingSpec == nullptr && s.re9Drawn != nullptr &&
        (gRe9.spec == nullptr || !s.re9SpecKnown))
    {
        gRe9.pendingSpec = s.re9Drawn;
        gRe9.pendingSpecDesc = gRe9.pendingCopyDesc = s.re9DrawnDesc;
        gRe9.pendingCopied = false;
    }
}

// The saves' resource (textures kSrvState at rest, buffers COMMON).
ComPtr<ID3D12Resource> CreateSave(ID3D12Device* device, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES& rest)
{
    D3D12_RESOURCE_DESC desc = d;
    desc.Alignment = 0;
    const bool buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    rest = buffer ? D3D12_RESOURCE_STATE_COMMON : kSrvState;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, rest, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    r->SetName(L"MLDN_HookRe9Save");
    return r;
}

// A write to the watched colour in slot k (a barrier into / out of UAV / copy / resolve, a draw without blending):
// its flag clears here, so the next blended draw copies again (the last write wins).
void OnWrite(ListState& s, ID3D12GraphicsCommandList* list, int k, const std::string& what)
{
    ++gFrame.writes;
    if (s.held[k])
    {
        ++gFrame.heldWrites;
        TraceLine(list, std::format("{}: WRITE after this list's copy point that followed a write (the hook set: the "
                                    "copy point holds, flag not cleared)",
                                    what));
        return;
    }
    if (s.run[k] == Run::Wrote)
        return;   // cleared since this list's last copy point
    s.run[k] = Run::Wrote;
    if (!CanRecord(list))
    {
        ++gFrame.otherQueue;
        TraceLine(list, std::format("{}: WRITE (not a direct list: flag not cleared)", what));
        return;
    }
    if (s.renderPass)
    {
        s.resetPending[k] = true;
        TraceLine(list, std::format("{}: WRITE (inside a render pass: the clear waits for its end)", what));
        return;
    }
    ClearFlag(s, list, k);
    s.resetPending[k] = false;
    ++gFrame.clears;
    TraceLine(list, std::format("{}: WRITE -> flag {} cleared", what, k));
}

PsoInfo FromBlend(const D3D12_BLEND_DESC& b)
{
    PsoInfo p;
    for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
    {
        const D3D12_RENDER_TARGET_BLEND_DESC& rt = b.RenderTarget[b.IndependentBlendEnable ? i : 0];
        if (rt.RenderTargetWriteMask == 0)
            continue;
        p.write |= uint8_t(1u << i);
        // blending on with ONE / ZERO / ADD writes the source as is: not a transparency
        const bool opaque = rt.SrcBlend == D3D12_BLEND_ONE && rt.DestBlend == D3D12_BLEND_ZERO &&
                            rt.BlendOp == D3D12_BLEND_OP_ADD;
        if (rt.BlendEnable && !opaque)
            p.blend |= uint8_t(1u << i);
    }
    return p;
}

// D3D12_DEPTH_STENCIL_DESC / DESC1 / DESC2 begin alike: DepthEnable, DepthWriteMask, DepthFunc
void ReadDepth(const void* dss, PsoInfo& p)
{
    uint32_t v[3];
    std::memcpy(v, dss, sizeof(v));
    p.depth = uint8_t(1u | (v[0] != 0 ? 2u : 0u) | (v[1] != 0 ? 4u : 0u));
    p.depthFunc = uint8_t(v[2]);
}

// A shader's id for the trace: its container digest (DXBC / DXIL), else a hash of its start
uint64_t ShaderId(const D3D12_SHADER_BYTECODE& code)
{
    if (code.pShaderBytecode == nullptr || code.BytecodeLength < 20)
        return 0;
    const auto* b = static_cast<const uint8_t*>(code.pShaderBytecode);
    uint64_t id = 0;
    if (std::memcmp(b, "DXBC", 4) == 0)
        std::memcpy(&id, b + 4, sizeof(id));
    if (id != 0)
        return id;
    id = 1469598103934665603ull;
    for (size_t i = 0; i < code.BytecodeLength && i < 256; ++i)
        id = (id ^ b[i]) * 1099511628211ull;
    return id;
}

std::string PsoDetail(const PsoInfo& p)
{
    const std::string depth = (p.depth & 1) == 0   ? std::string("depth state not given")
                              : (p.depth & 2) == 0 ? std::string("depth test off")
                                                   : std::format("depth test on (func {}), depth write {}", p.depthFunc,
                                                                 (p.depth & 4) != 0 ? "on" : "off");
    return std::format(", {}, PS {}", depth, p.ps != 0 ? std::format("{:016X}", p.ps) : std::string("none"));
}

std::string DrawArgs(const char* kind, UINT count, UINT instances)
{
    if (count == 0 && instances == 0)
        return {};
    if (std::strcmp(kind, "ExecuteIndirect") == 0)
        return std::format(" [{} commands at most]", count);
    if (std::strcmp(kind, "DispatchMesh") == 0)
        return std::format(" [{} groups]", count);
    return std::format(" [{} {} x {} instance{}]", count,
                       std::strcmp(kind, "DrawIndexedInstanced") == 0 ? "indices" : "vertices", instances,
                       instances == 1 ? "" : "s");
}

D3D12_BLEND_DESC DefaultBlend()
{
    D3D12_BLEND_DESC b {};
    for (auto& rt : b.RenderTarget)
    {
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    return b;
}

// A stream's subobject: the type, then the inner struct at its own alignment, the whole padded to a pointer
// (CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT). Returns false on a type it does not know (the PSO stays unknown).
template <class T> void Inner(size_t& size, size_t& align)
{
    size = sizeof(T);
    align = alignof(T);
}

bool ValidBlend(const D3D12_BLEND_DESC& b)
{
    if (uint32_t(b.AlphaToCoverageEnable) > 1 || uint32_t(b.IndependentBlendEnable) > 1)
        return false;
    for (const auto& rt : b.RenderTarget)
    {
        // 0 too: engines leave the unused targets' entries zeroed
        const auto blendOk = [](D3D12_BLEND v) { return uint32_t(v) <= uint32_t(D3D12_BLEND_INV_ALPHA_FACTOR); };
        const auto opOk = [](D3D12_BLEND_OP v) { return uint32_t(v) <= uint32_t(D3D12_BLEND_OP_MAX); };
        if (uint32_t(rt.BlendEnable) > 1 || uint32_t(rt.LogicOpEnable) > 1 || !blendOk(rt.SrcBlend) ||
            !blendOk(rt.DestBlend) || !blendOk(rt.SrcBlendAlpha) || !blendOk(rt.DestBlendAlpha) || !opOk(rt.BlendOp) ||
            !opOk(rt.BlendOpAlpha) || uint32_t(rt.LogicOp) > uint32_t(D3D12_LOGIC_OP_OR_INVERTED) ||
            rt.RenderTargetWriteMask > D3D12_COLOR_WRITE_ENABLE_ALL)
            return false;
    }
    return true;
}

// 0: walked to the end; 1: stopped at an unknown subobject type after the blend state (or found one by scanning on):
// the blend state is known; -1: unknown. failType: the type the walk stopped at.
int ParseStream(const D3D12_PIPELINE_STATE_STREAM_DESC& d, PsoInfo& info, uint32_t& failType)
{
    const auto* p = static_cast<const uint8_t*>(d.pPipelineStateSubobjectStream);
    if (p == nullptr)
        return -1;
    D3D12_BLEND_DESC blend = DefaultBlend();
    // compute: a CS with bytecode and no VS / MS with bytecode (some engines put every shader subobject in each stream,
    // the unused ones empty: RE Engine's graphics streams carry an empty CS)
    bool cs = false, graphicsShader = false, haveBlend = false;
    PsoInfo extra;   // the trace's fields
    const auto finish = [&]() {
        info = FromBlend(blend);
        info.compute = cs && !graphicsShader;
        info.depth = extra.depth;
        info.depthFunc = extra.depthFunc;
        info.ps = extra.ps;
    };
    size_t off = 0;
    const auto alignUp = [](size_t v, size_t a) { return (v + a - 1) / a * a; };
    while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d.SizeInBytes)
    {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p + off);
        size_t size = 0, align = 4;
        switch (type)
        {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: Inner<ID3D12RootSignature*>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: Inner<D3D12_SHADER_BYTECODE>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: Inner<D3D12_STREAM_OUTPUT_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: Inner<D3D12_BLEND_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: Inner<UINT>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: Inner<D3D12_RASTERIZER_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: Inner<D3D12_DEPTH_STENCIL_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: Inner<D3D12_INPUT_LAYOUT_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            Inner<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(size, align);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            Inner<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(size, align);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: Inner<D3D12_RT_FORMAT_ARRAY>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: Inner<DXGI_FORMAT>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: Inner<DXGI_SAMPLE_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: Inner<UINT>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: Inner<D3D12_CACHED_PIPELINE_STATE>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: Inner<D3D12_PIPELINE_STATE_FLAGS>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: Inner<D3D12_DEPTH_STENCIL_DESC1>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: Inner<D3D12_VIEW_INSTANCING_DESC>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: Inner<D3D12_DEPTH_STENCIL_DESC2>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: Inner<D3D12_RASTERIZER_DESC1>(size, align); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: Inner<D3D12_RASTERIZER_DESC2>(size, align); break;
        default:
        {
            failType = uint32_t(type);
            if (!haveBlend)   // scan on (pointer-aligned) for a BLEND subobject that reads as one
                for (size_t at = off + sizeof(void*); at + 4 + sizeof(D3D12_BLEND_DESC) <= d.SizeInBytes;
                     at += sizeof(void*))
                    if (*reinterpret_cast<const uint32_t*>(p + at) == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND &&
                        ValidBlend(*reinterpret_cast<const D3D12_BLEND_DESC*>(p + at + 4)))
                    {
                        blend = *reinterpret_cast<const D3D12_BLEND_DESC*>(p + at + 4);
                        haveBlend = true;
                        break;
                    }
            if (!haveBlend)
                return -1;
            finish();
            return 1;
        }
        }
        const size_t inner = alignUp(off + sizeof(type), align);
        if (inner + size > d.SizeInBytes)
        {
            failType = 1000 + uint32_t(type);   // ran past the end
            return -1;
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
        {
            blend = *reinterpret_cast<const D3D12_BLEND_DESC*>(p + inner);
            haveBlend = true;
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS)
        {
            const auto& code = *reinterpret_cast<const D3D12_SHADER_BYTECODE*>(p + inner);
            if (code.pShaderBytecode != nullptr && code.BytecodeLength > 0)
                (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS ? cs : graphicsShader) = true;
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS)
            extra.ps = ShaderId(*reinterpret_cast<const D3D12_SHADER_BYTECODE*>(p + inner));
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2)
            ReadDepth(p + inner, extra);
        off = alignUp(inner + size, sizeof(void*));
    }
    finish();
    return 0;
}

bool SameTexture(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format;
}

ComPtr<ID3D12Resource> CreateSnapshot(ID3D12Device* device, const D3D12_RESOURCE_DESC& d)
{
    D3D12_RESOURCE_DESC desc = d;
    desc.Alignment = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kSrvState, nullptr,
                                               IID_PPV_ARGS(&tex))))
        return nullptr;
    tex->SetName(L"MLDN_HookSnapshot");
    return tex;
}

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                                    const wchar_t* name, UINT64 width = 256)
{
    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = width;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = type;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&buffer))))
        return nullptr;
    buffer->SetName(name);
    return buffer;
}

// The flag buffer (zeroed: committed resources start cleared) and the upload buffer its values come from.
size_t SpareTarget(const HookSet* set) { return set != nullptr && set->emissiveBase ? 2 * kSpares : kSpares; }

bool CreateFlags(ID3D12Device* device, ComPtr<ID3D12Resource>& flag, ComPtr<ID3D12Resource>& consts)
{
    flag = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, L"MLDN_HookSnapshotFlags");
    consts = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, L"MLDN_HookSnapshotConsts");
    if (!flag || !consts)
        return false;
    void* mapped = nullptr;
    const D3D12_RANGE none { 0, 0 };
    if (FAILED(consts->Map(0, &none, &mapped)))
        return false;
    uint64_t values[kFlags + 1] {};   // zeros for every flag, a 1 at kConstOne
    values[kFlags] = 1;
    static_assert(sizeof(uint64_t) * kFlags == kConstOne && sizeof(values) <= 256);
    std::memcpy(mapped, values, sizeof(values));
    consts->Unmap(0, nullptr);
    return true;
}

// HookSet::emissiveBase: the snapshot minus the base, where the base was taken this frame (its flag), into an RGBA16F
// texture (MlDnHookSubtract.hlsl; the colour's format may not be writable: Pragmata's RGB9E5). Made and recorded by the
// evaluate with no lock held (its calls go through the hooks); the descriptors a ring (frames in flight read earlier
// ones).
constexpr UINT kSubRing = 16;
struct SubtractPass
{
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT inc = 0;
    uint64_t frame = 0;
    bool failed = false;   // not retried
    ComPtr<ID3D12Resource> out;   // the result (CreateSubtracted), the colour's size; replaced under gMutex
    UINT64 outW = 0;
    UINT outH = 0;
};
SubtractPass gSub;   // the evaluate's (one thread)

DXGI_FORMAT ViewFormat(DXGI_FORMAT f)   // a shader resource view's format for one of our textures
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS: return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

bool EnsureSubtract(ID3D12Device* device)
{
    if (gSub.pso || gSub.failed)
        return !gSub.failed;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
    D3D12_DESCRIPTOR_HEAP_DESC hd {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSubRing * 3;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateRootSignature(0, kMlDnHookSubtractCs, sizeof(kMlDnHookSubtractCs), IID_PPV_ARGS(&gSub.rs))) ||
        (pd.pRootSignature = gSub.rs.Get(), pd.CS = { kMlDnHookSubtractCs, sizeof(kMlDnHookSubtractCs) },
         FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&gSub.pso)))) ||
        FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&gSub.heap))))
    {
        LOG_INFO("[MLDN] snapshot: the emissive base's subtraction could not be created (the snapshot goes as is)");
        gSub = SubtractPass {};
        gSub.failed = true;
        return false;
    }
    gSub.inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

// The textures of the colour's size made for the subtraction's result: RGBA16F, writable, kSrvState at rest.
ComPtr<ID3D12Resource> CreateSubtracted(ID3D12Device* device, const D3D12_RESOURCE_DESC& d)
{
    D3D12_RESOURCE_DESC desc = d;
    desc.Alignment = 0;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kSrvState, nullptr,
                                               IID_PPV_ARGS(&tex))))
        return nullptr;
    tex->SetName(L"MLDN_HookSnapshotMinusBase");
    return tex;
}

// result = snap - base where flag `flagIndex` is set (else snap); every texture in kSrvState around it, the flag buffer
// in COMMON; the game's predication off around it.
void RecordSubtract(ID3D12Device* device, ID3D12GraphicsCommandList* list, const ListState& pred, ID3D12Resource* snap,
                    ID3D12Resource* base, ID3D12Resource* result, ID3D12Resource* flag, UINT flagIndex)
{
    const UINT first = UINT(gSub.frame++ % kSubRing) * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gSub.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = gSub.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(first) * gSub.inc;
    gpu.ptr += UINT64(first) * gSub.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv {};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = ViewFormat(snap->GetDesc().Format);
    device->CreateShaderResourceView(snap, &sv, cpu);
    cpu.ptr += gSub.inc;
    sv.Format = ViewFormat(base->GetDesc().Format);
    device->CreateShaderResourceView(base, &sv, cpu);
    cpu.ptr += gSub.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv {};
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(result, nullptr, &uv, cpu);
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(result, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Transition(flag, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
    };
    gRawBarrier(list, 2, b);
    PredicationOff(pred, list);
    ID3D12DescriptorHeap* heaps[] = { gSub.heap.Get() };
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(gSub.rs.Get());
    list->SetPipelineState(gSub.pso.Get());
    list->SetComputeRoot32BitConstant(0, flagIndex * UINT(kFlagStride), 0);
    list->SetComputeRootShaderResourceView(1, flag->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(2, gpu);
    const D3D12_RESOURCE_DESC rd = result->GetDesc();
    list->Dispatch(UINT((rd.Width + 7) / 8), (rd.Height + 7) / 8, 1);
    PredicationBack(pred, list);
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    gRawBarrier(list, 2, b);
}

// The real command list behind a Streamline proxy (the raw calls need the driver's object).
ID3D12GraphicsCommandList* RealList(ID3D12GraphicsCommandList* list)
{
    static const IID riid = [] {
        IID id {};
        IIDFromString(L"{ADEC44E2-61F0-45C3-AD9F-1B37379284FF}", &id);
        return id;
    }();
    IUnknown* real = nullptr;
    if (SUCCEEDED(list->QueryInterface(riid, reinterpret_cast<void**>(&real))) && real != nullptr)
    {
        real->Release();
        return reinterpret_cast<ID3D12GraphicsCommandList*>(real);
    }
    return list;
}

#ifdef MLDN_CAPTURE
// ---- The frame dump (gMutex held)
std::string Printable(std::string s)
{
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r')
            c = ' ';
    return s;
}

std::string DebugName(ID3D12Object* o)   // its debug name (wide or narrow), else empty
{
    UINT size = 0;
    if (SUCCEEDED(o->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, nullptr)) && size >= sizeof(wchar_t))
    {
        std::wstring w(size / sizeof(wchar_t), L'\0');
        if (SUCCEEDED(o->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, w.data())))
        {
            while (!w.empty() && w.back() == L'\0')
                w.pop_back();
            return Printable(wstring_to_string(w));
        }
    }
    size = 0;
    if (SUCCEEDED(o->GetPrivateData(WKPDID_D3DDebugObjectName, &size, nullptr)) && size > 0)
    {
        std::string a(size, '\0');
        if (SUCCEEDED(o->GetPrivateData(WKPDID_D3DDebugObjectName, &size, a.data())))
        {
            while (!a.empty() && a.back() == '\0')
                a.pop_back();
            return Printable(a);
        }
    }
    return {};
}

// A texture the dump takes: RR's colour's size, one mip / slice / sample, not depth, on a direct / compute list outside
// a render pass, within the caps (force: the evaluate's own, past the per-texture cap).
bool DumpTakes(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_DESC& d, bool force)
{
    if (r == nullptr || !gDumpBuf || gDump.load(std::memory_order_relaxed) != 2)
        return false;
    d = r->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != gDumpW || d.Height != gDumpH ||
        d.DepthOrArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1 ||
        (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) != 0)
        return false;
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return false;
    if (auto it = gLists.find(list); it != gLists.end() && it->second.renderPass)
        return false;
    if (gDumpEntries.size() >= kDumpMax ||
        (!force && gDumpCount[r] >= (SlotOf(r) >= 0 ? kDumpPerColour : kDumpPerTexture)))
    {
        ++gDumpSkipped;
        return false;
    }
    return true;
}

// The copy into the readback buffer; toCopy / back: the barriers around it (the texture's state now -> copy source ->
// back). The game's predication is off around it.
template <class ToCopy, class Back>
void DumpCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, const std::string& what,
              ToCopy toCopy, Back back)
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    constexpr UINT64 kAlign = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    gDumpDevice->GetCopyableFootprints(&d, 0, 1, (gDumpUsed + kAlign - 1) & ~(kAlign - 1), &fp, &rows, &rowBytes, &total);
    const UINT64 end = fp.Offset + UINT64(fp.Footprint.RowPitch) * rows;
    if (total == UINT64_MAX || rows == 0 || end > kDumpBytes)
    {
        ++gDumpSkipped;
        return;
    }
    ListState& s = gLists[list];
    if (s.predBuffer != nullptr)
        SetPredication(list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    toCopy();
    D3D12_TEXTURE_COPY_LOCATION dst {}, src {};
    dst.pResource = gDumpBuf.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    src.pResource = r;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    if (gRawCopyRegion != nullptr)
        gRawCopyRegion(list, &dst, &src);
    else
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    back();
    if (s.predBuffer != nullptr)
        SetPredication(list, s.predBuffer, s.predOffset, s.predOp);
    gDumpUsed = end;
    ++gDumpCount[r];

    DumpEntry e;
    e.seq = ++gDumpSeq;
    e.list = list;
    e.listType = list->GetType();
    DumpListState& dl = gDumpLists[list];
    if (!dl.pending)
        ++dl.gen, dl.pending = true;
    e.listGen = dl.gen;
    e.res = r;
    e.desc = d;
    e.fp = fp;
    e.rows = rows;
    e.rowBytes = rowBytes;
    e.what = what;
    e.name = DebugName(r);
    if (s.pso == nullptr)
        e.pso = "none";
    else if (s.pso == kStateObjectPso)
        e.pso = "a state object";
    else if (auto p = gPsos.find(s.pso); p == gPsos.end())
        e.pso = Ptr(s.pso) + " (not registered)";
    else
    {
        e.pso = Ptr(s.pso) + (p->second.compute ? std::string(" compute") : " graphics" + PsoDetail(p->second));
        if (reinterpret_cast<uintptr_t>(s.pso) > 0xFFFF)   // (below 64 KB: never an object)
            if (std::string n = DebugName(s.pso); !n.empty())
                e.pso += " \"" + n + "\"";
    }
    for (size_t i = 0; i < s.markers.size(); ++i)
        e.markers += (i ? " / " : "") + Printable(s.markers[i]);
    TraceLine(list, std::format("DUMP {:03}: texture {} \"{}\" format {}, {}; PSO {}", e.seq, Ptr(r), e.name,
                                int(d.Format), what, e.pso));
    gDumpEntries.push_back(std::move(e));
}

// A texture in a legacy state (render target / UAV / the evaluate's shader resource)
void DumpLegacy(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES state, const std::string& what,
                bool force = false)
{
    D3D12_RESOURCE_DESC d;
    if (gRawBarrier == nullptr || !DumpTakes(list, r, d, force))
        return;
    D3D12_RESOURCE_BARRIER b = Transition(r, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    DumpCopy(list, r, d, what, [&] { gRawBarrier(list, 1, &b); },
             [&] {
                 std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                 gRawBarrier(list, 1, &b);
             });
}

bool UavLayout(D3D12_BARRIER_LAYOUT l)
{
    return l == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS || l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
           l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS;
}

// A texture under enhanced barriers: its layout and access now (the game's barrier's "before"), through COPY_SOURCE
// and back with enhanced barriers of its own (the legacy equivalent if the driver's Barrier is not known)
void DumpEnhanced(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_BARRIER& t, const std::string& what)
{
    if (gRawEnhancedBarrier == nullptr)
    {
        DumpLegacy(list, t.pResource,
                   t.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                                                        : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   what + " (legacy barriers)");
        return;
    }
    D3D12_RESOURCE_DESC d;
    if (!DumpTakes(list, t.pResource, d, false))
        return;
    D3D12_TEXTURE_BARRIER x {};
    x.SyncBefore = D3D12_BARRIER_SYNC_ALL;
    x.SyncAfter = D3D12_BARRIER_SYNC_COPY;
    x.AccessBefore = t.AccessBefore;
    x.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    x.LayoutBefore = t.LayoutBefore;
    x.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
    x.pResource = t.pResource;
    x.Subresources = { 0xFFFFFFFF, 0, 0, 0, 0, 0 };   // all (one subresource)
    D3D12_BARRIER_GROUP g {};
    g.Type = D3D12_BARRIER_TYPE_TEXTURE;
    g.NumBarriers = 1;
    g.pTextureBarriers = &x;
    DumpCopy(list, t.pResource, d, what, [&] { gRawEnhancedBarrier(list, 1, &g); },
             [&] {
                 x.SyncBefore = D3D12_BARRIER_SYNC_COPY;
                 x.SyncAfter = D3D12_BARRIER_SYNC_ALL;
                 x.AccessBefore = D3D12_BARRIER_ACCESS_COPY_SOURCE;
                 x.AccessAfter = t.AccessBefore;
                 x.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
                 x.LayoutAfter = t.LayoutBefore;
                 gRawEnhancedBarrier(list, 1, &g);
             });
}

// A barrier batch, before the game's: textures leaving the render-target / UAV state, and UAV barriers on one
void DumpBarriers(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    constexpr D3D12_RESOURCE_STATES kProduced =
        D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    for (UINT i = 0; i < count; ++i)
    {
        const D3D12_RESOURCE_BARRIER& b = barriers[i];
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && b.UAV.pResource != nullptr)
            DumpLegacy(list, b.UAV.pResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "UAV barrier: its UAV work done");
        else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                 (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) == 0 && (b.Transition.StateBefore & kProduced) != 0 &&
                 (b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || b.Transition.Subresource == 0))
            DumpLegacy(list, b.Transition.pResource, b.Transition.StateBefore,
                       std::format("barrier {} -> {}: its producer done", StateName(b.Transition.StateBefore),
                                   StateName(b.Transition.StateAfter)));
    }
}

void DumpEnhancedBarriers(ID3D12GraphicsCommandList* list, UINT32 groups, const D3D12_BARRIER_GROUP* barrierGroups)
{
    for (UINT32 g = 0; g < groups; ++g)
    {
        const D3D12_BARRIER_GROUP& group = barrierGroups[g];
        if (group.Type != D3D12_BARRIER_TYPE_TEXTURE || group.pTextureBarriers == nullptr)
            continue;
        for (UINT32 i = 0; i < group.NumBarriers; ++i)
        {
            const D3D12_TEXTURE_BARRIER& t = group.pTextureBarriers[i];
            if ((t.LayoutBefore != D3D12_BARRIER_LAYOUT_RENDER_TARGET && !UavLayout(t.LayoutBefore)) ||
                (t.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0 ||
                (uint32_t(t.AccessBefore) & uint32_t(D3D12_BARRIER_ACCESS_NO_ACCESS)) != 0)
                continue;
            DumpEnhanced(list, t,
                         std::format("enhanced barrier layout {} -> {}, access {:#x} -> {:#x}: its producer done",
                                     uint32_t(t.LayoutBefore), uint32_t(t.LayoutAfter), uint32_t(t.AccessBefore),
                                     uint32_t(t.AccessAfter)));
        }
    }
}

// The files (a thread of its own, no lock held until the end): index.txt, then one raw image per copy (rows packed)
void WriteDump(std::unique_ptr<DumpJob> job)
{
    static std::atomic<uint32_t> dumps { 0 };   // one folder per dump
    const auto dir = Util::DllPath().parent_path() /
                     std::format(L"mldn_snapshot_dump_{}", dumps.fetch_add(1, std::memory_order_relaxed) + 1);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    UINT64 used = 0;
    for (const DumpEntry& e : job->entries)
        used = std::max(used, e.fp.Offset + UINT64(e.fp.Footprint.RowPitch) * e.rows);
    std::string note;
    uint8_t* mapped = nullptr;
    const D3D12_RANGE range { 0, SIZE_T(used) };
    if (job->entries.empty())
        note = "Dump: nothing copied (no texture of RR's colour's size left a render-target / UAV state)";
    else if (ec)
        note = "Dump: could not create " + wstring_to_string(dir.wstring());
    else if (FAILED(job->buffer->Map(0, &range, reinterpret_cast<void**>(&mapped))))
        note = "Dump: could not map its readback buffer";
    else
    {
        std::ofstream index(dir / "index.txt", std::ios::trunc);
        index << job->header << "\n";
        index << std::format("# {} copies ({} skipped: caps / size); submit = the list's place in ExecuteCommandLists "
                             "order among the lists with copies (- not seen), the call number after the colon\n",
                             job->entries.size(), job->skipped);
        index << "# seq\tfile\tsubmit\tqueue\tlist\tlist_type\ttexture\twidth\theight\tformat\trow_bytes\trows\tname\tpso"
                 "\tmarkers\twhat\n";
        for (const DumpEntry& e : job->entries)
        {
            const DumpSubmit* sub = nullptr;
            for (const DumpSubmit& x : job->submits)
                if (x.list == e.list && x.gen == e.listGen)
                {
                    sub = &x;
                    break;
                }
            const std::string file = std::format("{:03}.bin", e.seq);
            std::ofstream f(dir / file, std::ios::binary | std::ios::trunc);
            for (UINT y = 0; y < e.rows; ++y)
                f.write(reinterpret_cast<const char*>(mapped + e.fp.Offset + UINT64(y) * e.fp.Footprint.RowPitch),
                        std::streamsize(e.rowBytes));
            index << std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", e.seq, file,
                                 sub != nullptr ? std::format("{}:{}", sub->order, sub->call) : std::string("-"),
                                 sub != nullptr ? int(sub->queue) : -1, Ptr(e.list), int(e.listType), Ptr(e.res),
                                 e.desc.Width, e.desc.Height, int(e.desc.Format), e.rowBytes, e.rows, e.name, e.pso,
                                 e.markers, e.what);
        }
        const D3D12_RANGE none { 0, 0 };
        job->buffer->Unmap(0, &none);
        note = std::format("Dump written: {} textures ({} skipped) -> {}", job->entries.size(), job->skipped,
                           wstring_to_string(dir.wstring()));
    }
    LOG_INFO("[MLDN] snapshot dump: {}", note);
    job.reset();   // the readback buffer released, no lock held
    {
        std::scoped_lock lk(gMutex);
        gDumpNote = note;
    }
    gDump.store(0, std::memory_order_release);
}
#endif
} // namespace

// The lists' own vtable entries (below).
void STDMETHODCALLTYPE VtDrawInstanced(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT startVertex,
                                       UINT startInstance);
void STDMETHODCALLTYPE VtDrawIndexed(ID3D12GraphicsCommandList* list, UINT indices, UINT instances, UINT startIndex,
                                     INT baseVertex, UINT startInstance);
void STDMETHODCALLTYPE VtSetPso(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso);
void STDMETHODCALLTYPE VtSetPso1(ID3D12GraphicsCommandList* list, void* stateObject);
void STDMETHODCALLTYPE VtDispatchMesh(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE VtSetProgram(ID3D12GraphicsCommandList* list, const void* desc);
void* const kVtThunk[kVtFns] = { reinterpret_cast<void*>(&VtDrawInstanced), reinterpret_cast<void*>(&VtDrawIndexed),
                                 reinterpret_cast<void*>(&VtSetPso),        reinterpret_cast<void*>(&VtSetPso1),
                                 reinterpret_cast<void*>(&VtDispatchMesh),  reinterpret_cast<void*>(&VtSetProgram) };

uint32_t GameFlags(Target target)
{
    const HookSet* s = SetFor(target);
    return s != nullptr ? s->flags : 0u;
}

static std::atomic<bool> gStarted { false };   // Start ran this game's entry (its onExit pairs with it)

void Start()
{
    const Entry* e = GameHooksSetting() ? Match() : nullptr;
    if (e == nullptr)
        return;
    gStarted.store(true, std::memory_order_release);
    std::string sets;
    for (const HookSet* s : e->sets)
        if (s != nullptr)
            sets += std::format("; {} (flags {:#x})", s->name, s->flags);
    LOG_INFO("[MLDN] game hooks for {}{}{}{}", wstring_to_string(Util::ExePath().filename().wstring()), sets,
             e->onLoad ? ", onLoad" : "", e->onExit ? ", onExit" : "");
    if (e->onLoad != nullptr)
    {
        HANDLE thread = CreateThread(
            nullptr, 0,
            [](LPVOID fn) -> DWORD {
                reinterpret_cast<void (*)()>(fn)();
                return 0;
            },
            reinterpret_cast<LPVOID>(e->onLoad), 0, nullptr);
        if (thread != nullptr)
            CloseHandle(thread);
    }
}

void Stop()
{
    const Entry* e = gStarted.load(std::memory_order_acquire) ? Match() : nullptr;
    if (e != nullptr && e->onExit != nullptr)
        e->onExit();
    std::scoped_lock lk(gVtMutex);   // the lists' own vtables back as they were (those still holding ours)
    for (auto& entry : gVtTable)
    {
        void** vt = entry.key.load(std::memory_order_acquire);
        const VtOriginals* o = vt != nullptr ? entry.originals.load(std::memory_order_acquire) : nullptr;
        if (o == nullptr || !Writable(vt))
            continue;
        for (int f = 0; f < kVtFns; ++f)
            if (o->fn[f] != nullptr && vt[kVtSlot[f]] == kVtThunk[f])
                InterlockedExchangePointer(&vt[kVtSlot[f]], o->fn[f]);
    }
}

void NoteTrackedList(ID3D12GraphicsCommandList* list)
{
    if (list == nullptr)
        return;
    void** vt = *reinterpret_cast<void***>(list);
    gTrackedSetPso = vt[kSetPsoSlot];
    // the runtime: the module of Reset / ResourceBarrier (the driver's own vtables keep both), else D3D12Core by name
    uintptr_t b0 = 0, e0 = 0, b1 = 0, e1 = 0;
    if (ModuleRange(vt[10], b0, e0) && ModuleRange(vt[26], b1, e1) && b0 == b1)
        gRuntimeBase = b0, gRuntimeEnd = e0;
    else if (HMODULE core = GetModuleHandleW(L"D3D12Core.dll"); core != nullptr)
        ModuleRange(core, gRuntimeBase, gRuntimeEnd);
    LOG_INFO("[MLDN] snapshot: OptiScaler's own command list: vtable {}, SetPipelineState {}; the runtime {} - {}",
             Where(vt, false), Where(gTrackedSetPso, true), Where(reinterpret_cast<void*>(gRuntimeBase), false),
             Ptr(reinterpret_cast<void*>(gRuntimeEnd)));
}

namespace
{
bool Covered(void** vt)   // every entry the rule needs is ours or the runtime's (then the hooks see the call)
{
    for (int f = 0; f < kVtFns; ++f)
    {
        void* v = vt[kVtSlot[f]];
        if (v != kVtThunk[f] && !InRuntime(v))
            return false;
    }
    return true;
}

bool Skipped(void** vt)
{
    const int n = (std::min)(gVtSkippedCount.load(std::memory_order_acquire), int(std::size(gVtSkipped)));
    for (int i = 0; i < n; ++i)
        if (gVtSkipped[i].load(std::memory_order_relaxed) == vt)
            return true;
    return false;
}
} // namespace

void CheckListVtable(ID3D12GraphicsCommandList* list)
{
    if (list == nullptr || !gLive.load(std::memory_order_relaxed))
        return;
    void** vt = *reinterpret_cast<void***>(list);
    if (Covered(vt) || Skipped(vt))
        return;
    std::scoped_lock lk(gVtMutex);
    if (Covered(vt) || Skipped(vt))
        return;
    std::string entries;
    for (int f = 0; f < kVtFns; ++f)
        entries += std::format("{}{} {}", f > 0 ? ", " : "", kVtName[f], Where(vt[kVtSlot[f]], false));
    const long long offset = reinterpret_cast<const char*>(vt) - reinterpret_cast<const char*>(list);
    if (!Writable(vt))
    {
        const int i = gVtSkippedCount.load(std::memory_order_relaxed);
        if (i < int(std::size(gVtSkipped)))
        {
            gVtSkipped[i].store(vt, std::memory_order_relaxed);
            gVtSkippedCount.store(i + 1, std::memory_order_release);
        }
        if (i < 8)
            LOG_INFO("[MLDN] snapshot: command list {} (type {}): vtable {} is not private writable memory, left "
                     "alone: {}",
                     Ptr(list), int(list->GetType()), Where(vt, false), entries);
        return;
    }
    VtEntry* e = FindVt(vt);
    const bool repatch = e != nullptr;
    if (e == nullptr)
    {
        if (gVtUsed.load(std::memory_order_relaxed) >= kVtCap * 3 / 4)
        {
            if (gVtFull.fetch_add(1, std::memory_order_relaxed) == 0)
                LOG_INFO("[MLDN] snapshot: the lists' vtable table is full ({} vtables): further lists not patched",
                         gVtUsed.load());
            return;
        }
        size_t i = VtHash(vt);
        while (gVtTable[i].key.load(std::memory_order_relaxed) != nullptr)
            i = (i + 1) & (kVtCap - 1);
        e = &gVtTable[i];
        gVtUsed.fetch_add(1, std::memory_order_relaxed);
    }
    const VtOriginals* old = e->originals.load(std::memory_order_relaxed);
    auto* o = new VtOriginals;
    for (int f = 0; f < kVtFns; ++f)
    {
        void* v = vt[kVtSlot[f]];
        o->fn[f] = v == kVtThunk[f] ? (old != nullptr ? old->fn[f] : nullptr) : InRuntime(v) ? nullptr : v;
        if (o->fn[f] != nullptr)
            gVtLast[f].store(o->fn[f], std::memory_order_release);
    }
    e->originals.store(o, std::memory_order_release);   // (a replaced set stays allocated: a call may still read it)
    if (!repatch)
        e->key.store(vt, std::memory_order_release);
    for (int f = 0; f < kVtFns; ++f)
        if (o->fn[f] != nullptr && vt[kVtSlot[f]] != kVtThunk[f])
            InterlockedExchangePointer(&vt[kVtSlot[f]], kVtThunk[f]);   // aligned: callers see the old or the new
    const uint32_t n = (repatch ? gVtRepatched : gVtPatched).fetch_add(1, std::memory_order_relaxed);
    if (n < 3)
        LOG_INFO("[MLDN] snapshot: command list {} (type {}) on a vtable of its own ({}, list {:+#x}){}: {} -- the "
                 "entries outside the runtime now lead here first",
                 Ptr(list), int(list->GetType()), Ptr(vt), offset,
                 repatch ? ", patched again (a new list at a known address)" : "", entries);
}

void BindCounts(uint32_t& tracked, uint32_t& vtable)
{
    tracked = gCount.setPso.load();
    vtable = gCount.setPsoVt.load();
}

void ListVtableCounts(uint32_t& patched, uint32_t& draws)
{
    patched = gVtPatched.load() + gVtRepatched.load();
    draws = gCount.drawVt.load();
}

bool HasHookSet(Target target) { return SetFor(target) != nullptr; }

bool GameHooksSetting() { return Config::Instance()->MLDNGameHooks.value_or_default(); }

bool GuidesSetting() { return GameHooksSetting() && Config::Instance()->MLDNAutoDetectGuides.value_or_default(); }

bool SnapshotSetting() { return GuidesSetting() && DetectingSet(Target::Dlssd) != nullptr; }

bool InPlaceAsSet() { return !SnapshotSetting() || gLive.load(std::memory_order_relaxed); }

#ifdef MLDN_CAPTURE
bool ShowSnapshot() { return gShowSnapshot.load(std::memory_order_relaxed); }
void SetShowSnapshot(bool on) { gShowSnapshot.store(on, std::memory_order_relaxed); }
#endif

bool Live() { return gLive.load(std::memory_order_relaxed); }

void SetRawFns(RawBarrierFn barrier, RawPredicationFn predication, RawCopyFn copy)
{
    gRawCopy = copy;
    gRawBarrier = barrier;
    gRawPredication = predication;
}

#ifdef MLDN_CAPTURE
void SetRawDumpFns(RawEnhancedBarrierFn barrier, RawCopyRegionFn copyRegion)
{
    std::scoped_lock lk(gMutex);
    gRawEnhancedBarrier = barrier;
    gRawCopyRegion = copyRegion;
}
#endif

void SetRawComputeFns(RawDispatchFn dispatch, RawExecuteIndirectFn executeIndirect)
{
    std::scoped_lock lk(gMutex);
    gRawDispatch = dispatch;
    gRawExecuteIndirect = executeIndirect;
}

void OnDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
    if (list == nullptr || !gKeepCompute.load(std::memory_order_relaxed) || !gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    auto it = gLists.find(list);
    if (it == gLists.end())
        return;
    ListState& s = it->second;
    s.compute = {};
    s.compute.pso = s.pso;
    s.compute.x = x, s.compute.y = y, s.compute.z = z;
    s.computePending = true;
    if (s.re9MergeWindow)
        ++s.re9Calls, ++gRe9.windowCalls;
    else if (s.re9Window)
        ++s.re9Early;
}

void OnExecuteIndirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT maxCount,
                       ID3D12Resource* args, UINT64 argsOffset, ID3D12Resource* count, UINT64 countOffset)
{
    if (list == nullptr || !gKeepCompute.load(std::memory_order_relaxed) || !gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    auto it = gLists.find(list);
    if (it == gLists.end())
        return;
    ListState& s = it->second;
    auto pso = gPsos.find(s.pso);
    if (pso == gPsos.end() || !pso->second.compute)
        return;   // a graphics ExecuteIndirect (draws)
    s.compute = {};
    s.compute.pso = s.pso;
    s.compute.indirect = true;
    s.compute.signature = signature, s.compute.maxCount = maxCount;
    s.compute.args = args, s.compute.argsOffset = argsOffset;
    s.compute.count = count, s.compute.countOffset = countOffset;
    s.computePending = true;
    if (s.re9MergeWindow)
        ++s.re9Calls, ++gRe9.windowCalls;
    else if (s.re9Window)
        ++s.re9Early;
}

void AfterCompute(ID3D12GraphicsCommandList* list)
{
    if (list == nullptr || !gKeepCompute.load(std::memory_order_relaxed) || !gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    auto it = gLists.find(list);
    if (it == gLists.end() || !it->second.computePending)
        return;
    ListState& s = it->second;
    s.computePending = false;
    if (gSet == nullptr || !gSet->re9Merge || !s.re9MergeWindow || s.re9RunFailed || !CanRecord(list))
        return;
    // RE9: the merge's window -- this call re-run on the captures, right after the game's
    const std::string call = CallText(s.compute);
    if (!gRe9.diffPre || !gRe9.specPre || !gRe9.out || gRe9.spec == nullptr)
        gRe9.note = gRe9.spec == nullptr ? "the specular not known yet" : "its textures not made yet";
    else if (Re9FallbackCapture(s, list); Re9Run(s, list))
    {
        ++s.re9Runs, ++gRe9.reruns;
        gRe9.callNote = std::format("{}, PSO {}", call, Ptr(s.compute.pso));
        TraceLine(list, std::format("RE9: {} in the merge's window (PSO {}): RE-RUN on the captures after the game's "
                                    "({} textures saved / restored)",
                                    call, Ptr(s.compute.pso), s.re9Uavs.size() + (gRe9.specCopy != nullptr ? 2 : 1)));
        return;
    }
    s.re9RunFailed = true;
    TraceLine(list, std::format("RE9: {} in the merge's window (PSO {}): no re-run -- {}", call, Ptr(s.compute.pso),
                                gRe9.note));
}

void SetHooksLive(bool live)
{
    gLive.store(live, std::memory_order_release);
    LOG_INFO("[MLDN] snapshot before transparency: tracking hooks {}", live ? "in place" : "NOT in place");
}

void OnCreateRtv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                 D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    const bool tex2d = desc == nullptr || desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D;
    RtInfo info;
    if (resource != nullptr)
    {
        const D3D12_RESOURCE_DESC d = resource->GetDesc();
        info = { d.Width, d.Height, desc != nullptr && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : d.Format, d };
    }
    std::scoped_lock lk(gMutex);
    if (resource != nullptr)
        gRtInfo[resource] = info;
    if (gRtvIncrement == 0 && device != nullptr)
        gRtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (tex2d && resource != nullptr)
        gRtvs[handle.ptr] = resource;
    else
        gRtvs.erase(handle.ptr);
}

void OnCopyRtvs(ID3D12Device* device, UINT dstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts,
                const UINT* dstSizes, UINT srcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts, const UINT* srcSizes)
{
    if (!gLive.load(std::memory_order_relaxed) || device == nullptr || dstStarts == nullptr || srcStarts == nullptr)
        return;
    std::scoped_lock lk(gMutex);
    if (gRtvIncrement == 0)
        gRtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    // the two range lists walk in step, descriptor by descriptor (null sizes = ranges of one)
    UINT di = 0, dOff = 0, si = 0, sOff = 0;
    while (di < dstRanges && si < srcRanges)
    {
        const UINT dSize = dstSizes != nullptr ? dstSizes[di] : 1u, sSize = srcSizes != nullptr ? srcSizes[si] : 1u;
        if (dOff >= dSize)
        {
            ++di, dOff = 0;
            continue;
        }
        if (sOff >= sSize)
        {
            ++si, sOff = 0;
            continue;
        }
        const SIZE_T dst = dstStarts[di].ptr + SIZE_T(dOff) * gRtvIncrement;
        auto it = gRtvs.find(srcStarts[si].ptr + SIZE_T(sOff) * gRtvIncrement);
        if (it != gRtvs.end())
            gRtvs[dst] = it->second;
        else
            gRtvs.erase(dst);
        ++dOff, ++sOff;
    }
}

void OnCreatePso(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
{
    if (!gLive.load(std::memory_order_relaxed) || pso == nullptr)
        return;
    PsoInfo info = FromBlend(desc.BlendState);
    ReadDepth(&desc.DepthStencilState, info);
    info.ps = ShaderId(desc.PS);
    gCount.graphics.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lk(gMutex);
    gPsos[pso] = info;
}

void OnCreateComputePso(ID3D12PipelineState* pso)
{
    if (!gLive.load(std::memory_order_relaxed) || pso == nullptr)
        return;
    gCount.compute.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lk(gMutex);
    gPsos[pso] = PsoInfo { 0, 0, true };
}

void OnCreatePsoStream(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC& desc)
{
    if (!gLive.load(std::memory_order_relaxed) || pso == nullptr)
        return;
    PsoInfo info;
    uint32_t failType = 0;
    const int parsed = ParseStream(desc, info, failType);
    (parsed == 0 ? gCount.stream : parsed == 1 ? gCount.streamFallback : gCount.streamFailed)
        .fetch_add(1, std::memory_order_relaxed);
    if (parsed >= 0 && info.compute)
        gCount.streamCompute.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lk(gMutex);
    if (parsed >= 0)
        gPsos[pso] = info;
    else
        gPsos.erase(pso);   // unknown (a recycled address must not keep a dead PSO's entry)
    if (parsed != 0 && gStreamFailTypes[failType]++ == 0)
        LOG_INFO("[MLDN] snapshot: a pipeline stream stopped at subobject type {} ({} bytes): {}", failType,
                 desc.SizeInBytes, parsed > 0 ? "blend state found" : "PSO unknown");
}

void OnCreateCommandList(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial)
{
    if (!gLive.load(std::memory_order_relaxed) || list == nullptr)
        return;
    gCount.listCreate.fetch_add(1, std::memory_order_relaxed);
    CheckListVtable(list);
    ForgetDrawList(list);   // (a list at a destroyed one's address)
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s = {};
    s.pso = initial;
}

void OnLibraryPso() { gCount.library.fetch_add(1, std::memory_order_relaxed); }

void RecordStateObject(ID3D12GraphicsCommandList* list, bool program)
{
    (program ? gCount.setProgram : gCount.setPso1).fetch_add(1, std::memory_order_relaxed);
    if (!gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.pso = kStateObjectPso;
    ++(program ? s.setProgram : s.setPso1);
}

void OnSetStateObject(ID3D12GraphicsCommandList* list, bool program)
{
    if (!tInVtCall)
        RecordStateObject(list, program);
}

void OnObjectRelease(void* object)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    gPsos.erase(static_cast<ID3D12PipelineState*>(object));
    gLists.erase(static_cast<ID3D12GraphicsCommandList*>(object));
    gRtInfo.erase(static_cast<ID3D12Resource*>(object));   // adoption reads it, then the resource's desc
    // a watched texture gone (resources' final release reaches here too): its slot, or the reference to it as a copy
    // source, goes with it, so a new texture at the same address is not taken for it
    for (Slot& sl : gSlots)
    {
        if (sl.colour != nullptr && sl.colour == object)
        {
            if (sl.snap)
                gRetired.emplace_back(std::move(sl.snap), gEvaluations);
            if (sl.base)
                gRetired.emplace_back(std::move(sl.base), gEvaluations);
            sl = Slot {};
        }
        if (sl.source == object)
            sl.source = nullptr;
        if (sl.pendingSource == object)
            sl.pendingSource = nullptr;
    }
    // RE9's learned textures / PSO
    for (ID3D12Resource** p : { &gRe9.colour, &gRe9.spec, &gRe9.specCopy, &gRe9.pendingSpec })
        if (*p == object)
            *p = nullptr;
    std::erase_if(gRe9.drawn, [object](const auto& o) { return o.res == object; });
    for (ID3D12Resource*& g : gRe9.guides)
        if (g == object)
            g = nullptr;
    if (gRe9.mergePso == object)
        gRe9.mergePso = nullptr;
    if (gRe9.closePso == object)
        gRe9.closePso = nullptr;
    for (auto* v : { &gRe9.outputs, &gRe9.closeOutputs })
        std::erase_if(*v, [object](const auto& o) { return o.first == object; });
}

void OnReset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    CheckListVtable(list);   // the driver moves a list onto its own vtable at its first Close / Reset
    ForgetDrawList(list);
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s = {};
    s.pso = initial;
}

void RecordSetPso(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    if (!gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.pso = pso;
    ++s.setPso;
}

// The lists' own vtable entries: the rule's bookkeeping, then the driver's function. Only the outermost call counts (an
// original that reaches a runtime hook or another entry of ours records nothing more).
void STDMETHODCALLTYPE VtDrawInstanced(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT startVertex,
                                       UINT startInstance)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
    const Fn original = Original<Fn>(list, kVtDrawInstanced);
    const bool outer = !tInVtCall;
    if (outer)
    {
        gCount.drawVt.fetch_add(1, std::memory_order_relaxed);
        BeforeDraw(list, "DrawInstanced", vertices, instances);
    }
    tInVtCall = true;
    original(list, vertices, instances, startVertex, startInstance);
    tInVtCall = !outer;
}

void STDMETHODCALLTYPE VtDrawIndexed(ID3D12GraphicsCommandList* list, UINT indices, UINT instances, UINT startIndex,
                                     INT baseVertex, UINT startInstance)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
    const Fn original = Original<Fn>(list, kVtDrawIndexed);
    const bool outer = !tInVtCall;
    if (outer)
    {
        gCount.drawVt.fetch_add(1, std::memory_order_relaxed);
        BeforeDraw(list, "DrawIndexedInstanced", indices, instances);
    }
    tInVtCall = true;
    original(list, indices, instances, startIndex, baseVertex, startInstance);
    tInVtCall = !outer;
}

void STDMETHODCALLTYPE VtSetPso(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
    const Fn original = Original<Fn>(list, kVtSetPso);
    const bool outer = !tInVtCall;
    if (outer)
    {
        gCount.setPsoVt.fetch_add(1, std::memory_order_relaxed);
        RecordSetPso(list, pso);
    }
    tInVtCall = true;
    original(list, pso);
    tInVtCall = !outer;
}

void STDMETHODCALLTYPE VtSetPso1(ID3D12GraphicsCommandList* list, void* stateObject)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, void*);
    const Fn original = Original<Fn>(list, kVtSetPso1);
    const bool outer = !tInVtCall;
    if (outer)
        RecordStateObject(list, false);
    tInVtCall = true;
    original(list, stateObject);
    tInVtCall = !outer;
}

void STDMETHODCALLTYPE VtDispatchMesh(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    const Fn original = Original<Fn>(list, kVtDispatchMesh);
    const bool outer = !tInVtCall;
    if (outer)
    {
        gCount.drawVt.fetch_add(1, std::memory_order_relaxed);
        BeforeDraw(list, "DispatchMesh", x * y * z, 0);
    }
    tInVtCall = true;
    original(list, x, y, z);
    tInVtCall = !outer;
}

void STDMETHODCALLTYPE VtSetProgram(ID3D12GraphicsCommandList* list, const void* desc)
{
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const void*);
    const Fn original = Original<Fn>(list, kVtSetProgram);
    const bool outer = !tInVtCall;
    if (outer)
        RecordStateObject(list, true);
    tInVtCall = true;
    original(list, desc);
    tInVtCall = !outer;
}

void OnSetPso(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    gCount.setPso.fetch_add(1, std::memory_order_relaxed);
    if (tInVtCall || !gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.pso = pso;
    ++s.setPso;
}

void OnSetPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.predBuffer = buffer;
    s.predOffset = offset;
    s.predOp = op;
}

void OnSetRenderTargets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                        BOOL singleRange)
{
    CheckListVtable(list);
    ForgetDrawList(list);
    if (!gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.rtCount = 0;
    for (auto& r : s.rts)
        r = nullptr;
    if (handles == nullptr)
        return;
    s.rtCount = (std::min)(count, UINT(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    for (UINT i = 0; i < s.rtCount; ++i)
    {
        const SIZE_T h = singleRange ? handles[0].ptr + SIZE_T(i) * gRtvIncrement : handles[i].ptr;
        auto it = gRtvs.find(h);
        s.rts[i] = it != gRtvs.end() ? it->second : nullptr;
        if (SlotOf(s.rts[i]) >= 0 || Adopt(list, s.rts[i], "OMSetRenderTargets") >= 0)
            TraceLine(list, std::format("OMSetRenderTargets: colour {} at slot {} (of {})", Ptr(s.rts[i]), i, count));
    }
}

void OnBeginRenderPass(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    ForgetDrawList(list);
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.renderPass = true;
    s.rtCount = 0;
    for (auto& r : s.rts)
        r = nullptr;
    if (rts == nullptr)
        return;
    s.rtCount = (std::min)(count, UINT(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    for (UINT i = 0; i < s.rtCount; ++i)
    {
        auto it = gRtvs.find(rts[i].cpuDescriptor.ptr);
        s.rts[i] = it != gRtvs.end() ? it->second : nullptr;
        if (SlotOf(s.rts[i]) >= 0 || (gWatching.load(std::memory_order_relaxed) && Adopt(list, s.rts[i], "BeginRenderPass") >= 0))
            TraceLine(list, std::format("BeginRenderPass: colour {} at slot {}", Ptr(s.rts[i]), i));
    }
}

void OnEndRenderPass(ID3D12GraphicsCommandList* list)
{
    if (!gLive.load(std::memory_order_relaxed))
        return;
    ForgetDrawList(list);
    std::scoped_lock lk(gMutex);
    ListState& s = gLists[list];
    s.renderPass = false;
    s.rtCount = 0;
    for (auto& r : s.rts)
        r = nullptr;
    for (UINT k = 0; k < kSlots; ++k)
        if (s.resetPending[k] && CanRecord(list))
        {
            ClearFlag(s, list, int(k));
            s.resetPending[k] = false;
            ++gFrame.clears;
            TraceLine(list, std::format("EndRenderPass: flag {} cleared (a write inside the pass)", k));
        }
}

void OnBarrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    CheckListVtable(list);
    const bool dump = DumpRecording();
    if ((!gWatching.load(std::memory_order_relaxed) && !dump) || barriers == nullptr)
        return;
    std::scoped_lock lk(gMutex);
#ifdef MLDN_CAPTURE
    if (dump)
        DumpBarriers(list, count, barriers);
#endif
    if (!gWatching.load(std::memory_order_relaxed))
        return;
    if (gSet != nullptr && gSet->re9Merge)
        Re9Barrier(list, count, barriers);
    ListState* s = nullptr;
    for (UINT i = 0; i < count; ++i)
    {
        const D3D12_RESOURCE_BARRIER& b = barriers[i];
        ID3D12Resource* r = b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV          ? b.UAV.pResource
                            : b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b.Transition.pResource
                                                                               : nullptr;
        int k = SlotOf(r);
        if (k < 0 && b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            k = Adopt(list, r, "a barrier");
        if (k < 0)
            continue;
        if (s == nullptr)
            s = &gLists[list];
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
        {
            OnWrite(*s, list, k, std::format("UAV barrier on colour {}", Ptr(r)));
            continue;
        }
        const D3D12_RESOURCE_STATES before = b.Transition.StateBefore, after = b.Transition.StateAfter;
        const std::string what =
            std::format("barrier colour {}: {} -> {}{}", Ptr(r), StateName(before), StateName(after),
                        (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ? " (begin only)"
                        : (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) ? " (end only)"
                                                                           : "");
        constexpr D3D12_RESOURCE_STATES kWrites =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST;
        // the emissive base: the colour as a UAV pass begins, the first in the frame in GPU order (its flag)
        if (gSet != nullptr && gSet->emissiveBase && gSlots[k].base && (after & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
            !(before & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) && !(b.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) &&
            !s->renderPass && CanRecord(list) && SameTexture(r->GetDesc(), gSlots[k].desc))
        {
            PredicatedCopyTo(*s, list, kBaseFlag0 + UINT(k), gSlots[k].base.Get(), r, before, true);
            ++gFrame.baseCaptures;
            TraceLine(list, what + ": a UAV pass begins -- EMISSIVE BASE (taken if the first in the frame in GPU order)");
        }
        if (CopyTarget(k, r) && ((before | after) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == 0)
            TraceLine(list, what + ": the colour, filled from its watched copy source (a transfer, not a write)");
        else if (((before | after) & kWrites) != 0)
            OnWrite(*s, list, k, what);
        else
            TraceLine(list, what);
    }
}

void OnEnhancedBarrier(ID3D12GraphicsCommandList* list, UINT32 groups, const D3D12_BARRIER_GROUP* barrierGroups)
{
    const bool dump = DumpRecording();
    if ((!gWatching.load(std::memory_order_relaxed) && !dump) || barrierGroups == nullptr)
        return;
    std::scoped_lock lk(gMutex);
#ifdef MLDN_CAPTURE
    if (dump)
        DumpEnhancedBarriers(list, groups, barrierGroups);
#endif
    if (!gWatching.load(std::memory_order_relaxed))
        return;
    for (UINT32 g = 0; g < groups; ++g)
    {
        const D3D12_BARRIER_GROUP& group = barrierGroups[g];
        if (group.Type != D3D12_BARRIER_TYPE_TEXTURE || group.pTextureBarriers == nullptr)
            continue;
        for (UINT32 i = 0; i < group.NumBarriers; ++i)
        {
            const D3D12_TEXTURE_BARRIER& t = group.pTextureBarriers[i];
            int k = SlotOf(t.pResource);
            if (k < 0)
                k = Adopt(list, t.pResource, "an enhanced barrier");
            if (k < 0)
                continue;
            const std::string what = std::format("enhanced barrier colour {}: access {:#x} -> {:#x}, layout {} -> {}",
                                                 Ptr(t.pResource), uint32_t(t.AccessBefore), uint32_t(t.AccessAfter),
                                                 uint32_t(t.LayoutBefore), uint32_t(t.LayoutAfter));
            constexpr uint32_t kWriteAccess = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_COPY_DEST |
                                              D3D12_BARRIER_ACCESS_RESOLVE_DEST;
            const auto writeLayout = [](D3D12_BARRIER_LAYOUT l) {
                return l == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS || l == D3D12_BARRIER_LAYOUT_COPY_DEST ||
                       l == D3D12_BARRIER_LAYOUT_RESOLVE_DEST || l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
                       l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS ||
                       l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST || l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST;
            };
            const auto uavLayout = [](D3D12_BARRIER_LAYOUT l) {
                return l == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS || l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
                       l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS;
            };
            if (CopyTarget(k, t.pResource) &&
                ((uint32_t(t.AccessBefore) | uint32_t(t.AccessAfter)) & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) == 0 &&
                !uavLayout(t.LayoutBefore) && !uavLayout(t.LayoutAfter))
                TraceLine(list, what + ": the colour, filled from its watched copy source (a transfer, not a write)");
            else if (((uint32_t(t.AccessBefore) | uint32_t(t.AccessAfter)) & kWriteAccess) != 0 ||
                     writeLayout(t.LayoutBefore) || writeLayout(t.LayoutAfter))
                OnWrite(gLists[list], list, k, what);
            else
                TraceLine(list, what);
        }
    }
}

#ifdef MLDN_CAPTURE
bool TraceRecording() { return gTrace.load(std::memory_order_relaxed) == 2; }

void OnMarker(ID3D12GraphicsCommandList* list, int op, const std::string& name)
{
    if (!TraceRecording())
        return;
    std::scoped_lock lk(gMutex);
    auto& markers = gLists[list].markers;
    if (op > 0)
        markers.push_back(name.empty() ? "?" : name);
    else if (op < 0 && !markers.empty())
        markers.pop_back();
}
#endif

void BeforeDraw(ID3D12GraphicsCommandList* list, const char* kind, UINT count, UINT instances)
{
    if (tInVtCall || !gWatching.load(std::memory_order_relaxed) || list == nullptr)
        return;
    const uint32_t gen = gWatchGen.load(std::memory_order_acquire);
    if (gTrace.load(std::memory_order_relaxed) != 2)
        if (const DrawFilter* f = FindFilter(list, false);
            f != nullptr && f->state.load(std::memory_order_acquire) == gen << 1)
            return;   // no watched colour among this list's targets
    std::scoped_lock lk(gMutex);
    auto it = gLists.find(list);
    if (it == gLists.end())
        return;
    ListState& s = it->second;
    const bool re9 = gSet != nullptr && gSet->re9Merge;
    const bool re9Spec = re9 && gRe9.spec != nullptr;   // RE9's specular, and what could be it, watched too
    bool watched = false;
    for (UINT slot = 0; slot < s.rtCount; ++slot)
        watched = watched || SlotOf(s.rts[slot]) >= 0 || (re9Spec && s.rts[slot] == gRe9.spec) ||
                  (re9 && Re9Shaped(s.rts[slot]) != nullptr);
    if (DrawFilter* f = FindFilter(list, true); f != nullptr)
        f->state.store(gen << 1 | (watched ? 1u : 0u), std::memory_order_release);
    ++s.draws;
    auto pso = gPsos.find(s.pso);
    bool known = pso != gPsos.end();
    if (known && pso->second.compute)
    {
        if (std::strcmp(kind, "ExecuteIndirect") == 0)
        {
            ++gFrame.dispatches;
            return;   // an ExecuteIndirect dispatching
        }
        ++gFrame.drawsUnderCompute;   // a draw cannot run under a compute PSO: the registry is wrong, so unknown
        known = false;
    }
    // RE9: blended / see-through draws into textures of RR's colour's shape counted: the one with the most is the specular
    if (re9 && known)
        for (UINT slot = 0; slot < s.rtCount; ++slot)
        {
            if (((pso->second.write >> slot) & 1u) == 0 ||
                (((pso->second.blend >> slot) & 1u) == 0 && !Re9SpecSeeThrough(pso->second)))
                continue;
            if (const D3D12_RESOURCE_DESC* rd = Re9Shaped(s.rts[slot]))
            {
                auto t = std::find_if(gRe9.drawn.begin(), gRe9.drawn.end(),
                                      [&](const auto& o) { return o.res == s.rts[slot]; });
                if (t == gRe9.drawn.end())
                    t = gRe9.drawn.insert(t, { s.rts[slot], *rd, 0 });
                ++t->draws;
            }
        }
    // RE9: a see-through draw into its specular -- a capture point (Re9SpecCapture: taken where its lighting is done and
    // no capture ran before, in GPU order), one per list until the specular's next UAV pass ends in it
    if (re9Spec && known && !s.re9SpecTaken && gRe9.specPre && gRe9.go)
        for (UINT slot = 0; slot < s.rtCount; ++slot)
        {
            if (s.rts[slot] != gRe9.spec || ((pso->second.write >> slot) & 1u) == 0 || !Re9SpecSeeThrough(pso->second))
                continue;
            s.re9SpecTaken = true;
            const std::string what = std::format("RE9: {} #{} into the specular {} tests depth without writing it (RT "
                                                 "slot {}, PSO {}{})",
                                                 kind, s.draws, Ptr(gRe9.spec), slot, Ptr(s.pso), PsoDetail(pso->second));
            if (s.renderPass || !CanRecord(list))
            {
                TraceLine(list, what + ": inside a render pass or not a direct list, no capture point");
                break;
            }
            Re9SpecCapture(s, list, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ++gRe9.specCaptures;
            TraceLine(list, what + ": a CAPTURE POINT of the specular (taken where its lighting is done and no capture "
                                   "ran before, in GPU order)");
            break;
        }
    if (gTrace.load(std::memory_order_relaxed) == 2)
    {
        ++gTraceSeq;
        for (UINT slot = 0; slot < s.rtCount; ++slot)
        {
            TraceTarget& t = gTraceTargets[s.rts[slot]];   // null: an RTV the hooks never saw made
            const PsoKind psoKind = s.pso == nullptr                          ? kNullPso
                                    : s.pso == kStateObjectPso                 ? kStateObject
                                    : !known                                   ? kUnknownPso
                                    : (pso->second.blend >> slot) & 1u ? kBlendedPso
                                                                               : kOpaquePso;
            ++t.draws[psoKind];
            if (t.firstSeq == 0)
                t.firstSeq = gTraceSeq;
            if (psoKind == kBlendedPso && t.firstBlendSeq == 0)
            {
                t.firstBlendSeq = gTraceSeq;
                t.firstBlendAt = std::format("{} #{} of list {}, PSO {}{}", kind, s.draws, Ptr(list), Ptr(s.pso),
                                             s.markers.empty() ? "" : ", in " + s.markers.back());
            }
        }
    }
    for (UINT slot = 0; slot < s.rtCount; ++slot)
    {
        ID3D12Resource* r = s.rts[slot];
        const int k = SlotOf(r);
        if (k < 0)
            continue;
        const bool blend = known && (pso->second.blend & (1u << slot)) != 0;
        const bool write = !known || (pso->second.write & (1u << slot)) != 0;
        // the game's hook set: what this draw is to the snapshot (why: it decided otherwise than the blend state)
        const char* why = nullptr;
        const DrawFacts facts { known ? &pso->second : nullptr, blend, write };
        const DrawRole role = gSet != nullptr && gSet->draw != nullptr ? gSet->draw(facts, why) : BlendState(facts);
        if (why != nullptr)
            ++(role == DrawRole::SeeThrough ? gFrame.ruleSeeThrough : gFrame.ruleNotWrites);
        if (role == DrawRole::Neither && why != nullptr)
            TraceLine(list, std::format("{} #{} {}", kind, s.draws, why));
        if (!known)
            ++gFrame.unknownPso;
        const PsoKind psoKind = s.pso == nullptr          ? kNullPso
                                : s.pso == kStateObjectPso ? kStateObject
                                : !known                   ? kUnknownPso
                                : blend                    ? kBlendedPso
                                                           : kOpaquePso;
        ++gFrame.colourDraws[psoKind];
        ++s.colourDraws[psoKind];
        if (gTrace.load(std::memory_order_relaxed) == 2 && gTraceDrawLines++ < 400)
            TraceLine(list, std::format("{} #{} into colour {} (RT slot {} of {}, PSO {}: {}{}){}", kind, s.draws, Ptr(r),
                                        slot, s.rtCount, Ptr(s.pso), kPsoKindName[psoKind],
                                        known ? std::format(", blend mask {:#x} write mask {:#x}{}", pso->second.blend,
                                                            pso->second.write, PsoDetail(pso->second))
                                              : "",
                                        DrawArgs(kind, count, instances)));
        if (role == DrawRole::SeeThrough)
        {
            ++gFrame.seeThrough;
            if (s.run[k] == Run::Copied)
                continue;   // a copy point already since this list's last write
            const std::string what = std::format("{} #{} {} into colour {} (RT slot {}, PSO {})", kind, s.draws,
                                                 why != nullptr ? why : "blended", Ptr(r), slot, Ptr(s.pso));
            if (s.renderPass)
            {
                ++gFrame.inRenderPass;
                TraceLine(list, what + ": inside a render pass, no copy point");
                continue;
            }
            if (!CanRecord(list))
            {
                ++gFrame.otherQueue;
                TraceLine(list, what + ": not a direct list, no copy point");
                continue;
            }
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            if (!SameTexture(d, r == gSlots[k].colour ? gSlots[k].desc : gSlots[k].sourceDesc))
                continue;
            if (s.resetPending[k])
            {
                ClearFlag(s, list, k);
                s.resetPending[k] = false;
                ++gFrame.clears;
            }
            PredicatedCopy(s, list, UINT(k), r, D3D12_RESOURCE_STATE_RENDER_TARGET, true);
            s.held[k] = gSet != nullptr && gSet->copyHolds && s.run[k] == Run::Wrote;
            s.run[k] = Run::Copied;
            ++gFrame.copyPoints;
            gFrame.lastCopyPoint = std::format("{} #{} of list {}, PSO {}{}", kind, s.draws, Ptr(list), Ptr(s.pso),
                                               s.markers.empty() ? "" : ", in " + s.markers.back());
            TraceLine(list, what + ": COPY POINT (the GPU copies unless an earlier copy point ran since the last write)");
        }
        else if (role == DrawRole::Write)
            OnWrite(s, list, k,
                    std::format("{} #{} writes colour {} without blending (RT slot {}, PSO {}{})", kind, s.draws, Ptr(r),
                                slot, Ptr(s.pso), known ? "" : ", unknown PSO"));
    }
}

void OnEvaluateDlssd(NVSDK_NGX_Parameter& params, ID3D12GraphicsCommandList* commandList, bool use)
{
    // the game's DLSSD hook set while the lever is on
    const HookSet* set =
        use && gLive.load(std::memory_order_acquire) && GuidesSetting() ? DetectingSet(Target::Dlssd) : nullptr;
    const bool on = set != nullptr;
    ID3D12Resource* colour = nullptr;
    if (params.Get(NVSDK_NGX_Parameter_Color, reinterpret_cast<void**>(&colour)) != NVSDK_NGX_Result_Success)
        colour = nullptr;
    ID3D12GraphicsCommandList* list = commandList != nullptr ? RealList(commandList) : nullptr;

    // GPU objects, created with no lock held: the flags once, a snapshot per new colour / size
    D3D12_RESOURCE_DESC d {};
    bool supported = false;
    if (on && colour != nullptr)
    {
        d = colour->GetDesc();
        supported = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1 &&
                    d.MipLevels == 1 && d.DepthOrArraySize == 1;
    }
#ifdef MLDN_CAPTURE
    // the frame dump's readback buffer (no lock held) when one is requested
    ComPtr<ID3D12Device> dumpDevice;
    ComPtr<ID3D12Resource> dumpBuf;
    std::unique_ptr<DumpJob> dumpJob;
    if (gDump.load(std::memory_order_relaxed) == 1 && on && supported &&
        SUCCEEDED(colour->GetDevice(IID_PPV_ARGS(&dumpDevice))))
        dumpBuf = CreateBuffer(dumpDevice.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, L"MLDN_HookDump",
                               kDumpBytes);
#endif
    bool needFlags = false, needSnap = false;
    size_t needSpares = 0;
    // the emissive base: a base texture per watched colour, the subtraction's pipeline and result
    const bool emissive = on && supported && set->emissiveBase;
    struct BaseWant
    {
        UINT slot;
        ID3D12Resource* colour;
        D3D12_RESOURCE_DESC desc;
        ComPtr<ID3D12Resource> tex;
    };
    std::vector<BaseWant> baseWant;
    // RE9's merge re-run: its captures / snapshot textures, the saves for what it learned this frame
    const bool re9 = on && supported && set->re9Merge;
    ID3D12Resource* re9Guides[std::size(kRe9Guides)] {};
    for (UINT g = 0; re9 && g < std::size(kRe9Guides); ++g)
        re9Guides[g] = NgxTexture(params, kRe9Guides[g]);
    bool re9Textures = false, re9NeedGo = false;
    std::vector<D3D12_RESOURCE_DESC> re9WantDescs;   // the saves the next re-run needs (by shape / format)
    std::vector<D3D12_RESOURCE_DESC> re9Want;        // those missing from the pool
    {
        std::scoped_lock lk(gMutex);
        needFlags = on && !gFlag;
        if (re9)
        {
            re9Textures = !gRe9.diffPre || !SameTexture(gRe9.desc, d);
            re9NeedGo = !gRe9.go;
            if (!gRe9.windowDescs.empty())
                re9WantDescs = gRe9.windowDescs;   // what the last re-run wanted
            else   // learning: the colour's last closing batch, the specular and its copy
            {
                for (const auto& o : gRe9.closePso != nullptr ? gRe9.closeOutputs : gRe9.outputs)
                    re9WantDescs.push_back(o.second);
                const bool pending = gRe9.pendingSpec != nullptr;
                if (pending || gRe9.spec != nullptr)
                {
                    re9WantDescs.push_back(pending ? gRe9.pendingSpecDesc : gRe9.specDesc);
                    re9WantDescs.push_back(pending ? gRe9.pendingCopyDesc : gRe9.copyDesc);
                }
            }
            std::vector<Re9Save*> got;
            std::vector<size_t> missing;
            Re9MatchSaves(re9WantDescs, got, &missing);
            for (size_t i : missing)
                re9Want.push_back(re9WantDescs[i]);
        }
        if (emissive)
            for (UINT i = 0; i < kSlots; ++i)
                if (gSlots[i].snap && !gSlots[i].base)
                    baseWant.push_back({ i, gSlots[i].colour, gSlots[i].desc, nullptr });
        const int k = SlotOf(colour);
        needSnap = supported && (k < 0 || !SameTexture(gSlots[k].desc, d));
        // adoption on, or turned on by this evaluate (a new colour texture of the last new one's shape)
        const bool activating = !gAdopt && supported && k < 0 && gNewColours >= 1 && SameTexture(gLastNewDesc, d) &&
                                gEvaluations - gLastNewColour <= kAdoptWindow;
        const size_t have = SameTexture(gAdoptDesc, d) ? gSpares.size() : 0;
        const size_t target = SpareTarget(set);
        if (on && supported && set->adopt && (gAdopt || activating) && have < target)
            needSpares = target - have;
    }
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> flag, consts, fresh, subFresh;
    std::vector<ComPtr<ID3D12Resource>> freshSpares;
    ComPtr<ID3D12Resource> re9Fresh[3], re9GoFresh;
    std::vector<Re9Save> re9Saves;
    if ((needFlags || needSnap || needSpares > 0 || emissive || re9Textures || re9NeedGo || !re9Want.empty()) &&
        colour != nullptr && SUCCEEDED(colour->GetDevice(IID_PPV_ARGS(&device))))
    {
        if (re9NeedGo)
            re9GoFresh = CreateBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                                      L"MLDN_HookRe9Gate");
        if (re9Textures)
        {
            static const wchar_t* const kNames[3] = { L"MLDN_HookRe9Diffuse", L"MLDN_HookRe9Specular",
                                                      L"MLDN_HookRe9Merged" };
            for (int i = 0; i < 3; ++i)
                if ((re9Fresh[i] = CreateSnapshot(device.Get(), d)))
                    re9Fresh[i]->SetName(kNames[i]);
        }
        for (const D3D12_RESOURCE_DESC& rd : re9Want)
        {
            Re9Save v { rd };
            if ((v.save = CreateSave(device.Get(), rd, v.rest)))
                re9Saves.push_back(std::move(v));
        }
        for (BaseWant& w : baseWant)
            if ((w.tex = CreateSnapshot(device.Get(), w.desc)))
                w.tex->SetName(L"MLDN_HookEmissiveBase");
        if (emissive && EnsureSubtract(device.Get()) && (!gSub.out || gSub.outW != d.Width || gSub.outH != d.Height))
            subFresh = CreateSubtracted(device.Get(), d);
        for (size_t i = 0; i < needSpares; ++i)
            if (ComPtr<ID3D12Resource> sp = CreateSnapshot(device.Get(), d))
                freshSpares.push_back(std::move(sp));
        if (needFlags && !CreateFlags(device.Get(), flag, consts))
            flag.Reset(), consts.Reset();
        if (needSnap)
            fresh = CreateSnapshot(device.Get(), d);
    }

    std::vector<std::string> traceOut;
    std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> freed;
    ID3D12Resource* out = nullptr;
    bool shown = false;   // debug: the snapshot shown in place of the colour
    // recorded after the lock (their calls go through the hooks): the emissive base's subtraction, then the flags'
    // clear (the subtraction reads the base's flag)
    ListState pred;   // the evaluate list's predication
    ComPtr<ID3D12Resource> clearFlag, clearConsts, clearGo, subSnap, subBase, subFlag;
    UINT subFlagIndex = 0;
    std::string emissiveStatus;
    {
        std::scoped_lock lk(gMutex);
        if (flag && !gFlag)
        {
            gFlag.Swap(flag);
            gConsts.Swap(consts);
        }
        if (!on)
        {
            // the lever off (or the hooks not in place): nothing watched; the snapshot textures, adoption's spares and
            // the flags go (only the running path keeps buffers), freed once the GPU is past them
            for (Slot& sl : gSlots)
            {
                if (sl.snap)
                    gRetired.emplace_back(std::move(sl.snap), gEvaluations);
                if (sl.base)
                    gRetired.emplace_back(std::move(sl.base), gEvaluations);
                sl = Slot {};
            }
            if (gFlag)
                gRetired.emplace_back(std::move(gFlag), gEvaluations);
            if (gConsts)
                gRetired.emplace_back(std::move(gConsts), gEvaluations);
            gLastNewDesc = {};   // on again: the colour's first sight is no new texture (adoption stays off)
        }
        // the emissive bases: placed on their slots (still the same texture), or all dropped without the hook set's need
        for (BaseWant& w : baseWant)
            if (w.tex && gSlots[w.slot].colour == w.colour && gSlots[w.slot].snap && !gSlots[w.slot].base &&
                SameTexture(gSlots[w.slot].desc, w.desc))
                gSlots[w.slot].base = std::move(w.tex);
            else if (w.tex)
                gRetired.emplace_back(std::move(w.tex), gEvaluations);
        if (subFresh)
        {
            if (gSub.out)
                gRetired.emplace_back(std::move(gSub.out), gEvaluations);
            gSub.out = std::move(subFresh);
            gSub.outW = d.Width;
            gSub.outH = d.Height;
        }
        if (!emissive)
        {
            for (Slot& sl : gSlots)
                if (sl.base)
                    gRetired.emplace_back(std::move(sl.base), gEvaluations);
            if (gSub.out)
                gRetired.emplace_back(std::move(gSub.out), gEvaluations);
        }
        if (gAdopt && (set == nullptr || !set->adopt))
        {
            gAdopt = false;   // the lever off, or a hook set without adoption
            for (auto& sp : gSpares)
                gRetired.emplace_back(std::move(sp), gEvaluations);
            gSpares.clear();
        }
        int k = SlotOf(colour);
        bool newSlot = false;
        if (fresh)
        {
            if (k < 0)
            {
                k = 0;   // the empty slot, else the one used longest ago
                for (UINT i = 0; i < kSlots; ++i)
                    if (!gSlots[i].snap || gSlots[i].lastUsed < gSlots[k].lastUsed)
                    {
                        k = int(i);
                        if (!gSlots[i].snap)
                            break;
                    }
            }
            if (gSlots[k].snap)
                gRetired.emplace_back(std::move(gSlots[k].snap), gEvaluations);
            if (gSlots[k].base)
                gRetired.emplace_back(std::move(gSlots[k].base), gEvaluations);
            const bool distinct = gColoursSeen.insert(colour).second;
            ++gNewColours;
            if (gNewColours <= 40 || gNewColours % 50 == 0)
                LOG_INFO("[MLDN] snapshot: a new colour texture {} ({}x{} format {}{}) -> slot {}{}; {} new so far, {} "
                         "distinct, the previous new one {} evaluations ago",
                         Ptr(colour), d.Width, d.Height, int(d.Format), distinct ? "" : ", seen before", k,
                         gSlots[k].colour != nullptr
                             ? std::format(" (replacing {}, last used {} evaluations ago)", Ptr(gSlots[k].colour),
                                           gEvaluations - gSlots[k].lastUsed)
                             : std::string(),
                         gNewColours, gColoursSeen.size(), gEvaluations - gLastNewColour);
            const uint64_t sinceNew = gEvaluations - gLastNewColour;
            gLastNewColour = gEvaluations;
            if (!gAdopt && set->adopt && gNewColours >= 2 && SameTexture(gLastNewDesc, d) && sinceNew <= kAdoptWindow)
            {
                gAdopt = true;
                gAdoptMisses = 0;
                LOG_INFO("[MLDN] snapshot: RR's colour is a new texture of the same shape again ({} evaluations after the "
                         "last): render targets of its shape are watched from their first use in a frame",
                         sinceNew);
            }
            gLastNewDesc = d;
            gSlots[k].colour = colour;
            gSlots[k].snap.Swap(fresh);
            gSlots[k].desc = d;
            gSlots[k].source = gSlots[k].pendingSource = nullptr;
            gSlots[k].adoptedAt = UINT64_MAX;
            newSlot = true;
        }
        // adoption's spares: RR's colour's shape (spares of another go)
        if (supported && set->adopt)
        {
            if (!SameTexture(gAdoptDesc, d))
            {
                for (auto& sp : gSpares)
                    gRetired.emplace_back(std::move(sp), gEvaluations);
                gSpares.clear();
            }
            gAdoptDesc = d;
            for (auto& sp : freshSpares)
                if (gSpares.size() < SpareTarget(set))
                    gSpares.push_back(std::move(sp));
        }
        // RE9's merge re-run: this frame's outcome; what it learned applied for the next frame
        bool re9Ran = false;
        std::string re9Status;
        if (re9 && k >= 0)
        {
            // the evaluate's list is the merge's: its own outcome (the lists record in parallel: the last one closed in any
            // list may be another's), else the last one's
            const auto own = gLists.find(list);
            const int outcome = own != gLists.end() && own->second.re9Outcome != 0 ? own->second.re9Outcome
                                : gRe9.rerun                                       ? 1
                                                                                   : -1;
            if (own != gLists.end())
                own->second.re9Outcome = 0;
            re9Ran = outcome > 0 && gRe9.out && !newSlot;
            gRe9.mvMissing = gRe9.mvWindow ? 0 : std::min(gRe9.mvMissing + 1, kRe9MvMissing);
            const size_t guidesKnown = std::count_if(std::begin(gRe9.guides), std::end(gRe9.guides),
                                                     [](const ID3D12Resource* g) { return g != nullptr; });
            const std::string points = std::format("diffuse captured {}x; the specular's capture points {} see-through "
                                                   "draw{} + {} at the game's copy / the merge; the specular {} ({} "
                                                   "see-through draws the frame before, taken {}x); RR's guides {} of {} "
                                                   "known, into UAV {}x",
                                                   gRe9.diffCaptures, gRe9.specCaptures,
                                                   gRe9.specCaptures == 1 ? "" : "s", gRe9.specCopyCaptures,
                                                   gRe9.spec != nullptr ? Ptr(gRe9.spec) : std::string("not known"),
                                                   gRe9.specDraws, gRe9.specChanges,
                                                   guidesKnown, std::size(gRe9.guides), gRe9.guideUavs);
            re9Status = re9Ran ? std::format(". RE9 merge: re-run on the captures this frame ({} of {} compute call{} in "
                                             "its window, each after the game's; it reads the specular{}; last {}; {})",
                                             gRe9.reruns, gRe9.windowCalls, gRe9.windowCalls == 1 ? "" : "s",
                                             gRe9.specCopy != nullptr ? "'s copy" : " itself, no copy this frame",
                                             gRe9.callNote, points)
                               : std::format(". RE9 merge: no re-run this frame -- {} ({} compute calls in its window; {})",
                                             !gRe9.note.empty()       ? gRe9.note
                                             : gRe9.windowCalls == 0 ? std::string("its window not seen (RR's colour in UAV "
                                                                                   "with its guides, or after the "
                                                                                   "specular's copy in that list)")
                                                                     : std::string("its window did not close"),
                                             gRe9.windowCalls, points);
            // the re-run lost after a frame with it: a flash when only for a frame (the see-through layer goes through the
            // denoiser, whose history lacks it), else a menu / a load
            if (!re9Ran && gRe9.ranLast && ++gRe9.drops <= 100)
                LOG_INFO("[MLDN] snapshot (RE9): the re-run lost at evaluate {} (drop {}, after {} evaluates with it){}{}",
                         gEvaluations, gRe9.drops, gRe9.ran, re9Status,
                         gRe9.drops == 100 ? "; further ones only counted" : "");
            gRe9.ran += re9Ran ? 1 : 0;
            gRe9.ranLast = re9Ran;
            re9Status += std::format(". So far {} evaluates with the re-run, lost {}x", gRe9.ran, gRe9.drops);
            if (re9Fresh[0] && re9Fresh[1] && re9Fresh[2])
            {
                for (ComPtr<ID3D12Resource>* t : { std::addressof(gRe9.diffPre), std::addressof(gRe9.specPre), std::addressof(gRe9.out) })
                    if (*t)
                        gRetired.emplace_back(std::move(*t), gEvaluations);
                gRe9.diffPre.Swap(re9Fresh[0]);
                gRe9.specPre.Swap(re9Fresh[1]);
                gRe9.out.Swap(re9Fresh[2]);
                gRe9.desc = d;
            }
            if (re9GoFresh && !gRe9.go)
                gRe9.go.Swap(re9GoFresh);
            gRe9.colour = colour;
            bool guidesNew = false;
            for (UINT g = 0; g < std::size(gRe9.guides); ++g)
            {
                ID3D12Resource* const r = re9Guides[g] != colour ? re9Guides[g] : nullptr;
                guidesNew = guidesNew || r != gRe9.guides[g];
                gRe9.guides[g] = r;
            }
            static uint32_t guideLogs = 0;   // (the first few changes: a game that moves them every frame would flood)
            if (guidesNew && guideLogs < 16)
            {
                std::string names;
                for (UINT g = 0; g < std::size(gRe9.guides); ++g)
                    names += std::format("{}{} {}", g ? ", " : "", kRe9Guides[g],
                                         gRe9.guides[g] != nullptr ? Ptr(gRe9.guides[g]) : std::string("none"));
                LOG_INFO("[MLDN] snapshot (RE9): RR's guides now {} (the motion vectors in UAV with RR's colour = the merge's "
                         "window){}",
                         names, ++guideLogs == 16 ? "; further changes not logged" : "");
            }
            Re9Learn();
            if (gRe9.closePso != nullptr)
            {
                if (gRe9.closePso != gRe9.mergePso)
                    LOG_INFO("[MLDN] snapshot (RE9): the merge = compute PSO {} ({} outputs in its closing batch)",
                             Ptr(gRe9.closePso), gRe9.closeOutputs.size());
                gRe9.mergePso = gRe9.closePso;
                gRe9.outputs = gRe9.closeOutputs;
            }
            // the saves: one per shape / format the merge's outputs, the specular and its copy need (others
            // go after a while)
            for (Re9Save& v : re9Saves)
                gRe9.saves.push_back(std::move(v));
            Re9KeepSaves(re9WantDescs);
            gRe9.rerun = false;
            gRe9.mvWindow = false;
            gRe9.closeMerge = false;
            gRe9.pendingCopied = false;
            gRe9.closePso = nullptr;
            gRe9.closeOutputs.clear();
            gRe9.pendingSpec = nullptr;
            gRe9.specCopy = nullptr;   // this frame's
            gRe9.diffCaptures = gRe9.specCaptures = gRe9.specCopyCaptures = 0;
            gRe9.windowCalls = gRe9.reruns = gRe9.guideUavs = 0;
            gRe9.callNote.clear();
            gRe9.note.clear();
        }
        else if (gRe9.colour != nullptr || gRe9.diffPre || gRe9.go || !gRe9.saves.empty())
            Re9Reset();   // the lever off, another hook set, or the colour unsupported
        const bool adoptedColour = k >= 0 && !newSlot && gSlots[k].adoptedAt == gEvaluations;
        if (adoptedColour)
            ++gAdoptHits, gAdoptMisses = 0;
        else if (gAdopt && gAdoptMisses >= kAdoptMissesOff)
        {
            gAdopt = false;   // on again at the next two new colours close together
            for (auto& sp : gSpares)
                gRetired.emplace_back(std::move(sp), gEvaluations);
            gSpares.clear();
            LOG_INFO("[MLDN] snapshot: {} adoptions without the colour among them: adoption off ({} adopted so far, {} "
                     "of them the colour in their frame)",
                     gAdoptMisses, gAdoptions, gAdoptHits);
        }
        if (on && k >= 0 && gFlag && list != nullptr && gRawBarrier != nullptr)
        {
            gSlots[k].lastUsed = gEvaluations;
            ListState& s = gLists[list];
            if (!newSlot)
            {
                // nothing blended on top since the colour's last write: the snapshot is the colour itself
                PredicatedCopy(s, list, UINT(k), colour, kSrvState, false);
                out = gSlots[k].snap.Get();
                if (re9Ran)
                    out = gRe9.out.Get();   // RE9: the merge re-run on the captures
            }
            // debug: the snapshot handed to the denoiser in place of the colour (kShowKey), the snapshot form dropped:
            // the picture is what the snapshot holds (whatever was drawn after the copy point is gone)
            shown = out != nullptr && gShowSnapshot.load(std::memory_order_relaxed);
            // the emissive base: subtracted after the lock, where it was taken this frame
            if (emissive && out != nullptr)
            {
                if (gSub.out && gSlots[k].base)
                {
                    subSnap = gSlots[k].snap;
                    subBase = gSlots[k].base;
                    subFlag = gFlag;
                    subFlagIndex = kBaseFlag0 + UINT(k);
                }
                emissiveStatus =
                    !gSlots[k].base ? std::string(". Emissive base: its texture not made yet (from the next frame)")
                    : !gSub.out     ? std::string(". Emissive base: the subtraction could not be made (snapshot as is)")
                                    : std::format(". Emissive base: {} capture point{} this frame (the first UAV pass's "
                                                  "start in GPU order), subtracted where one ran",
                                                  gFrame.baseCaptures, gFrame.baseCaptures == 1 ? "" : "s");
            }
            // every flag clears for the next frame (after the subtraction), RE9's specular capture gate too
            clearFlag = gFlag;
            clearConsts = gConsts;
            if (re9 && gRe9.go)
                clearGo = gRe9.go;
            pred.predBuffer = s.predBuffer;
            pred.predOffset = s.predOffset;
            pred.predOp = s.predOp;
        }

        // a full copy into the colour seen this frame: its source is watched from the next frame
        std::string sourceNote;
        if (k >= 0)
        {
            Slot& sl = gSlots[k];
            if (sl.pendingSource != sl.source)
                sourceNote = sl.pendingSource != nullptr
                                 ? std::format(". The colour is filled by a full copy from {}: watched from the next frame",
                                               Ptr(sl.pendingSource))
                                 : std::string(". The colour's copy source was not seen this frame: no longer watched");
            sl.source = sl.pendingSource;
            sl.sourceDesc = sl.pendingSourceDesc;
            sl.pendingSource = nullptr;
            // a copy source feeds one colour: the one that took a copy of it last (RR's colour changes texture, the old
            // one kept: the frame's events went to the first slot holding the source, the evaluate read the other's)
            // (a slot watching the source itself as its colour, adopted, goes: the source is this colour's)
            if (sl.source != nullptr)
                for (UINT i = 0; i < kSlots; ++i)
                    if (int(i) != k && gSlots[i].colour == sl.source)
                    {
                        if (gSlots[i].snap)
                            gRetired.emplace_back(std::move(gSlots[i].snap), gEvaluations);
                        if (gSlots[i].base)
                            gRetired.emplace_back(std::move(gSlots[i].base), gEvaluations);
                        gSlots[i] = Slot {};
                    }
                    else if (int(i) != k && gSlots[i].source == sl.source)
                        gSlots[i].source = gSlots[i].pendingSource = nullptr;
        }

        // the status: what this frame recorded
        if (!gLive.load(std::memory_order_relaxed))
            gStatus = SnapshotSetting() ? "Snapshot: the tracking hooks are not in place (restart the game with this on)"
                      : GuidesSetting() ? "Snapshot: no hook set detects guides in this game (to hook it anyway: untick and "
                                          "tick the box, save, restart)"
                                        : "Snapshot: off";
        else if (!use)
            gStatus = "Snapshot: not read by the backend serving Ray Reconstruction (the hooks pass every call through)";
        else if (!on)
            gStatus = "Snapshot: off -- the hooks pass every call through (nothing recorded, no snapshot to the denoiser, "
                      "its textures freed); restart the game to remove them";
        else if (colour != nullptr && !supported)
            gStatus = "Snapshot: the colour is not a plain 2D texture (not supported)";
        else if (out == nullptr && !shown)
            gStatus = !gFlag ? "Snapshot: could not create its buffers" : "Snapshot: a new colour texture (watched from the next frame)";
        else if (gFrame.copyPoints > 0)
            gStatus = std::format("Snapshot: {} copy point{} this frame ({} see-through draws, {} writes into the "
                                  "colour, {} flag clears); last at {}",
                                  gFrame.copyPoints, gFrame.copyPoints == 1 ? "" : "s", gFrame.seeThrough, gFrame.writes,
                                  gFrame.clears, gFrame.lastCopyPoint);
        else
            gStatus = std::format("Snapshot: no see-through draw into the colour this frame ({} writes): snapshot = "
                                  "colour",
                                  gFrame.writes);
        if (on)
        {
            gStatus += std::format(". Hook set: {}", set->name);
            if (gFrame.ruleSeeThrough > 0 || gFrame.ruleNotWrites > 0)
                gStatus += std::format(" ({} draws without blending taken as see-through, {} not counted as writes)",
                                       gFrame.ruleSeeThrough, gFrame.ruleNotWrites);
            gStatus += std::format(". Draws into the colour (or its copy source): {} blended, {} opaque, {} unknown PSO, {} null PSO, {} state "
                                   "object",
                                   gFrame.colourDraws[kBlendedPso], gFrame.colourDraws[kOpaquePso],
                                   gFrame.colourDraws[kUnknownPso], gFrame.colourDraws[kNullPso],
                                   gFrame.colourDraws[kStateObject]);
            if (gFrame.inRenderPass > 0 || gFrame.otherQueue > 0)
                gStatus += std::format(" [{} in render passes, {} on other queues]", gFrame.inRenderPass,
                                       gFrame.otherQueue);
            if (gFrame.dispatches > 0 || gFrame.drawsUnderCompute > 0)
                gStatus += std::format(". Under compute PSOs: {} ExecuteIndirect dispatches, {} draws (taken as unknown "
                                       "PSOs)",
                                       gFrame.dispatches, gFrame.drawsUnderCompute);
            gStatus += emissiveStatus;
            if (gFrame.heldWrites > 0)
                gStatus += std::format(". {} write{} after the copy point kept it (the hook set: the copy point after "
                                       "the lighting holds)",
                                       gFrame.heldWrites, gFrame.heldWrites == 1 ? "" : "s");
            if (shown)
                gStatus += ". DEBUG: the snapshot is shown in place of the colour";
            if (gAdopt)
                gStatus += std::format(". RR's colour changes texture: render targets of its shape are watched from their "
                                       "first use ({} this frame{}; {} of {} so far were the colour)",
                                       gFrame.adopted, adoptedColour ? ", the colour among them" : "", gAdoptHits,
                                       gAdoptions);
            if (k >= 0 && gSlots[k].source != nullptr && sourceNote.empty())
                gStatus += std::format(". The colour is a copy of {} (watched with it)", Ptr(gSlots[k].source));
            gStatus += sourceNote;
            gStatus += re9Status;
        }
        // every so often, the hooks' view in the log
        if (on && (gEvaluations == 300 || gEvaluations == 1500 || gEvaluations % 6000 == 5999))
            LOG_INFO("[MLDN] snapshot stats @{}: PSOs registered: graphics {}, compute {}, stream {} (+{} by the blend "
                     "scan, {} unknown; {} streams compute), library loads {}; known now {}; binds seen: SetPipelineState {} (runtime hook) "
                     "/ {} (the lists' own vtables), SetPipelineState1 {}, SetProgram {}; draws through the lists' own "
                     "vtables {}; lists created {}, their own vtables patched {} (again {}, left alone {}{}); RTVs {}; "
                     "colour textures: {} new, {} distinct, adopted {} ({} the colour in their frame); the runtime hook's "
                     "function now {}. {}",
                     gEvaluations, gCount.graphics.load(), gCount.compute.load(), gCount.stream.load(),
                     gCount.streamFallback.load(), gCount.streamFailed.load(), gCount.streamCompute.load(),
                     gCount.library.load(), gPsos.size(), gCount.setPso.load(), gCount.setPsoVt.load(),
                     gCount.setPso1.load(), gCount.setProgram.load(), gCount.drawVt.load(), gCount.listCreate.load(), gVtPatched.load(), gVtRepatched.load(),
                     gVtSkippedCount.load(), gVtFull.load() > 0 ? ", table full" : "", gRtvs.size(), gNewColours,
                     gColoursSeen.size(), gAdoptions, gAdoptHits, Where(gTrackedSetPso, true), gStatus);

#ifdef MLDN_CAPTURE
        // the frame dump: armed here (with a trace of the same frame), RR's colour and the snapshot added at the next
        // evaluate, written 8 evaluations after it (the GPU done with the frame)
        const int dump = gDump.load(std::memory_order_relaxed);
        if (dump == 1)
        {
            if (dumpBuf)
            {
                gDumpBuf.Swap(dumpBuf);
                gDumpDevice.Swap(dumpDevice);
                gDumpW = d.Width;
                gDumpH = d.Height;
                gDumpEntries.clear();
                gDumpCount.clear();
                gDumpLists.clear();
                gDumpSubmits.clear();
                gDumpOrder = gDumpCalls = gDumpSeq = gDumpSkipped = 0;
                gDumpUsed = 0;
                gDumpHeader = std::format("# MLDN frame dump, {}: from evaluate {}, RR's colour {} {}x{} format {}",
                                          wstring_to_string(Util::ExePath().filename().wstring()), gEvaluations,
                                          Ptr(colour), d.Width, d.Height, int(d.Format));
                gDumpNote = "Dump: recording one frame";
                gDump.store(2, std::memory_order_relaxed);
                if (gTrace.load(std::memory_order_relaxed) == 0)
                    gTrace.store(1, std::memory_order_relaxed);   // a trace of the same frame
            }
            else
            {
                gDumpNote = !on          ? "Dump: the snapshot hooks are off"
                            : !supported ? "Dump: RR's colour is not a plain 2D texture"
                                         : "Dump: could not create its readback buffer (768 MB)";
                gDump.store(0, std::memory_order_relaxed);
            }
        }
        else if (dump == 2)
        {
            if (on && k >= 0 && list != nullptr)
            {
                DumpLegacy(list, colour, kSrvState, "RR's colour at the evaluate", true);
                if (!newSlot && gSlots[k].snap)
                    DumpLegacy(list, gSlots[k].snap.Get(), kSrvState, "the snapshot at the evaluate", true);
                if (re9 && gRe9.diffPre && gRe9.specPre && gRe9.out)   // RE9: its captures, the merge re-run on them
                {
                    DumpLegacy(list, gRe9.diffPre.Get(), kSrvState, "RE9: the diffuse capture (before its draws)", true);
                    DumpLegacy(list, gRe9.specPre.Get(), kSrvState, "RE9: the specular capture (before its draws)", true);
                    if (re9Ran)
                        DumpLegacy(list, gRe9.out.Get(), kSrvState, "RE9: the merge re-run on the captures", true);
                }
                if (!newSlot && gSlots[k].base)   // read by the subtraction where its flag is set
                    DumpLegacy(list, gSlots[k].base.Get(), kSrvState, "the emissive base at the evaluate", true);
            }
            gDumpAt = gEvaluations;
            gDump.store(3, std::memory_order_relaxed);
            gDumpNote = std::format("Dump: {} textures copied, waiting for the GPU", gDumpEntries.size());
        }
        else if (dump == 3 && gEvaluations >= gDumpAt + 8)
        {
            dumpJob = std::make_unique<DumpJob>();
            dumpJob->buffer.Swap(gDumpBuf);
            dumpJob->entries.swap(gDumpEntries);
            dumpJob->submits.swap(gDumpSubmits);
            dumpJob->header = gDumpHeader;
            dumpJob->skipped = gDumpSkipped;
            dumpDevice.Swap(gDumpDevice);   // released below, no lock held
            gDumpCount.clear();
            gDumpLists.clear();
            gDump.store(4, std::memory_order_relaxed);
            gDumpNote = "Dump: writing";
        }
#endif

        // the trace: from one evaluate to the next
        const int trace = gTrace.load(std::memory_order_relaxed);
        if (trace == 2)
        {
            for (const auto& [l, ls] : gLists)
            {
                uint32_t n = 0;
                for (uint32_t c : ls.colourDraws)
                    n += c;
                if (n > 0)
                    gTraceLines.push_back(std::format(
                        "-- list {}: {} draws, binds SetPipelineState {} / SetPipelineState1 {} / SetProgram {}; into the "
                        "colour: {} blended, {} opaque, {} unknown PSO, {} null PSO, {} state object",
                        Ptr(l), ls.draws, ls.setPso, ls.setPso1, ls.setProgram, ls.colourDraws[kBlendedPso],
                        ls.colourDraws[kOpaquePso], ls.colourDraws[kUnknownPso], ls.colourDraws[kNullPso],
                        ls.colourDraws[kStateObject]));
            }
            std::vector<std::pair<ID3D12Resource*, const TraceTarget*>> targets;
            for (const auto& [r, t] : gTraceTargets)
                targets.emplace_back(r, &t);
            std::sort(targets.begin(), targets.end(),
                      [](const auto& a, const auto& b) { return a.second->firstSeq < b.second->firstSeq; });
            gTraceLines.push_back(std::format("-- {} render targets drawn into ({} draws), in the order of their first draw "
                                              "(CPU order):",
                                              targets.size(), gTraceSeq));
            for (size_t i = 0; i < targets.size() && i < 120; ++i)
            {
                const auto& [r, t] = targets[i];
                auto info = gRtInfo.find(r);
                const int k = SlotOf(r);
                gTraceLines.push_back(std::format(
                    "   target {}{}{}: blended {}, opaque {}, unknown PSO {}, null PSO {}, state object {}; first draw @{}{}",
                    r == nullptr ? std::string("(RTV not seen made)") : Ptr(r),
                    info != gRtInfo.end() ? std::format(" {}x{} format {}", info->second.width, info->second.height,
                                                        int(info->second.format))
                                          : "",
                    k >= 0 ? std::format(" [watched colour {}]", k) : "", t->draws[kBlendedPso], t->draws[kOpaquePso],
                    t->draws[kUnknownPso], t->draws[kNullPso], t->draws[kStateObject], t->firstSeq,
                    t->firstBlendSeq != 0 ? std::format("; first blended @{}: {}", t->firstBlendSeq, t->firstBlendAt)
                                          : ""));
            }
            gTraceLines.push_back(std::format(
                "-- PSOs registered: graphics {}, compute {}, stream {} (+{} by the blend scan, {} unknown; {} compute), library loads "
                "{}; known now {}; binds seen: SetPipelineState {} (runtime hook) / {} (the lists' own vtables), "
                "SetPipelineState1 {}, SetProgram {}; draws through the lists' own vtables {}; own vtables patched {} "
                "(again {}, left alone {})",
                gCount.graphics.load(), gCount.compute.load(), gCount.stream.load(), gCount.streamFallback.load(),
                gCount.streamFailed.load(), gCount.streamCompute.load(), gCount.library.load(), gPsos.size(),
                gCount.setPso.load(), gCount.setPsoVt.load(), gCount.setPso1.load(), gCount.setProgram.load(),
                gCount.drawVt.load(),
                gVtPatched.load(), gVtRepatched.load(), gVtSkippedCount.load()));
            gTraceLines.push_back(std::format("== evaluate: colour {}, list {}; {}", Ptr(colour), Ptr(list), gStatus));
            traceOut = std::move(gTraceLines);
            gTraceLines.clear();
            for (auto& [l, ls] : gLists)
                ls.markers.clear();
            gTrace.store(0, std::memory_order_relaxed);
        }
        else if (trace == 1 && on)
        {
            gTraceLines.clear();
            gTraceTargets.clear();
            gTraceSeq = 0;
            for (auto& [l, ls] : gLists)   // the per-list counts cover the traced frame
            {
                ls.setPso = ls.setPso1 = ls.setProgram = 0;
                std::fill(std::begin(ls.colourDraws), std::end(ls.colourDraws), 0u);
            }
            std::string watched;
            for (const Slot& sl : gSlots)
                if (sl.snap)
                    watched += " " + Ptr(sl.colour);
            gTraceLines.push_back(std::format("== MLDN snapshot trace, {}: colour {}, watched{}; {} new colour textures "
                                              "so far ({} distinct); the events on the watched colours from this "
                                              "evaluate to the next",
                                              wstring_to_string(Util::ExePath().filename().wstring()), Ptr(colour),
                                              watched, gNewColours, gColoursSeen.size()));
            gTrace.store(2, std::memory_order_relaxed);
        }

        gFrame = {};
        gTraceDrawLines = 0;
        gSet = set;
        gSpareTarget = SpareTarget(set);
        gKeepCompute.store(re9, std::memory_order_relaxed);
        gWatching.store(on && gFlag && SlotOf(colour) >= 0, std::memory_order_release);
        gWatchGen.fetch_add(1, std::memory_order_release);   // the watched set may have changed: the draw filters lapse
        ++gEvaluations;
        auto keep = std::stable_partition(gRetired.begin(), gRetired.end(),
                                          [](const auto& r) { return gEvaluations - r.second <= 8; });
        for (auto i = keep; i != gRetired.end(); ++i)   // idle 8 evaluations, in kSrvState: adoption's spares first
            if (gAdopt && gSpares.size() < gSpareTarget && SameTexture(i->first->GetDesc(), gAdoptDesc))
                gSpares.push_back(std::move(i->first));
            else
                freed.push_back(std::move(*i));
        gRetired.erase(keep, gRetired.end());
    }
    freed.clear();   // released with no lock held (with flag / consts / fresh / RE9's if unused)
    for (auto& t : re9Fresh)
        t.Reset();
    re9GoFresh.Reset();
    re9Saves.clear();
#ifdef MLDN_CAPTURE
    dumpBuf.Reset();
    dumpDevice.Reset();
    if (dumpJob)
        std::thread(WriteDump, std::move(dumpJob)).detach();
#endif
    if (subSnap && device)
    {
        RecordSubtract(device.Get(), list, pred, subSnap.Get(), subBase.Get(), gSub.out.Get(), subFlag.Get(),
                       subFlagIndex);
        out = gSub.out.Get();
    }
    if (clearFlag)
    {
        D3D12_RESOURCE_BARRIER b[2] = { Transition(clearFlag.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                   D3D12_RESOURCE_STATE_COPY_DEST) };
        if (clearGo)
            b[1] = Transition(clearGo.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        const UINT n = clearGo ? 2 : 1;
        gRawBarrier(list, n, b);
        PredicationOff(pred, list);
        list->CopyBufferRegion(clearFlag.Get(), 0, clearConsts.Get(), 0, kFlagBytes);
        if (clearGo)
            list->CopyBufferRegion(clearGo.Get(), 0, clearConsts.Get(), 0, kFlagStride);
        PredicationBack(pred, list);
        for (UINT i = 0; i < n; ++i)
            std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        gRawBarrier(list, n, b);
    }
#ifdef MLDN_CAPTURE
    params.Set(kShowKey, shown ? out : nullptr);
#endif
    params.Set(kSnapshotKey, shown ? nullptr : out);

#ifdef MLDN_CAPTURE
    if (!traceOut.empty())
    {
        static std::atomic<uint32_t> traces { 0 };   // one file per trace (a second press keeps the first)
        const auto path = Util::DllPath().parent_path() /
                          std::format(L"mldn_snapshot_trace_{}.txt", traces.fetch_add(1, std::memory_order_relaxed) + 1);
        std::ofstream f(path, std::ios::trunc);
        for (const auto& line : traceOut)
            f << line << "\n";
        std::scoped_lock lk(gMutex);
        gStatus += " | trace written: " + wstring_to_string(path.wstring());
        LOG_INFO("[MLDN] snapshot trace: {} lines -> {}", traceOut.size(), wstring_to_string(path.wstring()));
    }
#endif
}

#ifdef MLDN_CAPTURE
std::string SnapshotStatus()
{
    std::scoped_lock lk(gMutex);
    return gDumpNote.empty() ? gStatus : gStatus + " | " + gDumpNote;
}

void RequestTrace() { gTrace.store(1, std::memory_order_relaxed); }

void RequestDump()
{
    int idle = 0;
    gDump.compare_exchange_strong(idle, 1, std::memory_order_relaxed);
}

bool DumpBusy() { return gDump.load(std::memory_order_relaxed) != 0; }

void OnExecuteLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    const int dump = gDump.load(std::memory_order_relaxed);
    if ((dump != 2 && dump != 3) || queue == nullptr || lists == nullptr)
        return;
    const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
    std::vector<ID3D12GraphicsCommandList*> real(count);   // (a Streamline proxy's list: the driver's object)
    for (UINT i = 0; i < count; ++i)
        real[i] = lists[i] != nullptr ? RealList(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i])) : nullptr;
    std::scoped_lock lk(gMutex);
    ++gDumpCalls;
    for (ID3D12GraphicsCommandList* l : real)
    {
        auto it = gDumpLists.find(l);
        if (it == gDumpLists.end() || !it->second.pending)
            continue;
        it->second.pending = false;
        gDumpSubmits.push_back({ l, it->second.gen, ++gDumpOrder, gDumpCalls, type });
    }
}
#endif

void OnCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src, const char* what, bool full)
{
    if (list == nullptr || dst == nullptr || !gWatching.load(std::memory_order_relaxed))
        return;
    std::scoped_lock lk(gMutex);
    const int kc = gSet != nullptr && gSet->followCopy ? ColourSlotOf(dst) : -1;   // the hook set follows the copy source
    if (full && kc >= 0 && src != nullptr && src != dst && gSlots[kc].source != src)
    {
        const D3D12_RESOURCE_DESC sd = src->GetDesc();   // being copied now: alive
        if (sd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && sd.Width == gSlots[kc].desc.Width &&
            sd.Height == gSlots[kc].desc.Height && sd.SampleDesc.Count == 1 && sd.MipLevels == 1 &&
            sd.DepthOrArraySize == 1)
        {
            gSlots[kc].pendingSource = src;
            gSlots[kc].pendingSourceDesc = sd;
        }
    }
    else if (full && kc >= 0 && src != nullptr && gSlots[kc].source == src)
        gSlots[kc].pendingSource = src;   // still fed from it
    // RE9: its specular = the source of the game's full copy into another texture of RR's colour's shape (learned for
    // the next frame); that copy of the learned specular = this frame's copy (a new texture every frame in bursts),
    // in COPY_DEST now
    if (gSet != nullptr && gSet->re9Merge && full && src != nullptr && src != dst && gRe9.colour != nullptr &&
        src != gRe9.colour && dst != gRe9.colour && gRe9.desc.Width != 0)
    {
        const D3D12_RESOURCE_DESC sd = src->GetDesc(), dd = dst->GetDesc();   // being copied now: alive
        if (CopyCompatible(sd, gRe9.desc) && CopyCompatible(dd, gRe9.desc))
        {
            gRe9.pendingCopied = true;
            if (gRe9.pendingSpec != src)
            {
                gRe9.pendingSpec = src;
                gRe9.pendingSpecDesc = sd;
                gRe9.pendingCopyDesc = dd;
            }
            bool fallback = false;
            if (src == gRe9.spec)
            {
                gRe9.specCopy = dst;
                gRe9.copyDesc = dd;
                ListState& s = gLists[list];
                // the specular's fallback capture: as the game copies it, where no capture ran this frame (GPU order)
                if (gRe9.specPre && CanRecord(list))
                {
                    PredicatedCopyTo(s, list, kRe9SpecFlag, gRe9.specPre.Get(), src,
                                     s.re9SpecKnown ? s.re9SpecState : D3D12_RESOURCE_STATE_COPY_SOURCE, false);
                    ++gRe9.specCopyCaptures;
                    fallback = true;
                }
                s.re9Copy = dst;
                s.re9CopyState = D3D12_RESOURCE_STATE_COPY_DEST;
                s.re9CopyKnown = true;
            }
            TraceLine(list, std::format("RE9: {} copied whole into {}: the specular and {}{}", Ptr(src), Ptr(dst),
                                        src == gRe9.spec ? "this frame's copy of it" : "its copy (learned next frame)",
                                        fallback ? "; the specular captured here where no capture ran before (GPU order)"
                                                 : ""));
        }
    }
    if (gTrace.load(std::memory_order_relaxed) != 2)
        return;
    const auto blendedInto = [](ID3D12Resource* r) {
        auto t = gTraceTargets.find(r);
        return t != gTraceTargets.end() && t->second.draws[kBlendedPso] > 0;
    };
    const int kd = SlotOf(dst), ks = SlotOf(src);
    if (kd < 0 && ks < 0 && !blendedInto(src) && !blendedInto(dst))
        return;
    const auto name = [](ID3D12Resource* r, int k) {
        auto info = gRtInfo.find(r);
        return Ptr(r) + (k >= 0 ? std::format(" [watched colour {}]", k) : "") +
               (info != gRtInfo.end() ? std::format(" ({}x{} format {})", info->second.width, info->second.height,
                                                    int(info->second.format))
                                      : "");
    };
    TraceLine(list, std::format("{} @{}: {} -> {}", what, gTraceSeq, name(src, ks), name(dst, kd)));
}
} // namespace MlDnHooks
