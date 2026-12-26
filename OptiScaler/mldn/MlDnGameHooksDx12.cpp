#include "pch.h"
#include "MlDnGameHooks.h"

#include "State.h"
#include "Util.h"

#include <detours/detours.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <vector>

// [MLDN] The game hooks' tracking hooks (D3D12): detours of their own on the device, command list, pipeline library and
// release calls the snapshot rule reads (mldn/MlDnGameHooks.cpp), put in once at device creation. They chain on any
// detour already on the same function (OptiScaler's frame generation tracking, other tools) and call through to it.

using Microsoft::WRL::ComPtr;

namespace
{
// ---- Device
using PFN_CreateGraphicsPipelineState = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
                                                                    REFIID, void**);
using PFN_CreateComputePipelineState = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
                                                                   REFIID, void**);
using PFN_CreateCommandList = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                          ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using PFN_CreateRenderTargetView = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*,
                                                            const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescriptors = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                     UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                     D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CopyDescriptorsSimple = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CreatePipelineState = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*,
                                                            REFIID, void**);
// ---- Pipeline library (PSO caches)
using PFN_LoadGraphicsPipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR,
                                                             const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_LoadComputePipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR,
                                                            const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_LoadPipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR,
                                                     const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
// ---- Command list
using PFN_Reset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_CopyTextureRegion = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT,
                                                       UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using PFN_CopyResource = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
using PFN_SetPipelineState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_ResourceBarrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                                        BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_SetPredication = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64,
                                                    D3D12_PREDICATION_OP);
using PFN_ExecuteIndirect = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                                     ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using PFN_BeginRenderPass = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT,
                                                     const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                                     const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using PFN_EndRenderPass = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*);
using PFN_SetPipelineState1 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, ID3D12StateObject*);
using PFN_DispatchMesh = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, UINT, UINT, UINT);
using PFN_Barrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);
using PFN_SetProgram = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList10*, const D3D12_SET_PROGRAM_DESC*);
#ifdef MLDN_CAPTURE
using PFN_SetMarker = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const void*, UINT);
using PFN_EndEvent = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
#endif
using PFN_Release = ULONG(STDMETHODCALLTYPE*)(IUnknown*);

PFN_CreateGraphicsPipelineState o_CreateGraphicsPipelineState = nullptr;
PFN_CreateComputePipelineState o_CreateComputePipelineState = nullptr;
PFN_CreateCommandList o_CreateCommandList = nullptr;
PFN_CreateRenderTargetView o_CreateRenderTargetView = nullptr;
PFN_CopyDescriptors o_CopyDescriptors = nullptr;
PFN_CopyDescriptorsSimple o_CopyDescriptorsSimple = nullptr;
PFN_CreatePipelineState o_CreatePipelineState = nullptr;
PFN_LoadGraphicsPipeline o_LoadGraphicsPipeline = nullptr;
PFN_LoadComputePipeline o_LoadComputePipeline = nullptr;
PFN_LoadPipeline o_LoadPipeline = nullptr;
PFN_Reset o_Reset = nullptr;
PFN_DrawInstanced o_DrawInstanced = nullptr;
PFN_DrawIndexedInstanced o_DrawIndexedInstanced = nullptr;
PFN_Dispatch o_Dispatch = nullptr;
PFN_CopyTextureRegion o_CopyTextureRegion = nullptr;
PFN_CopyResource o_CopyResource = nullptr;
PFN_SetPipelineState o_SetPipelineState = nullptr;
PFN_ResourceBarrier o_ResourceBarrier = nullptr;
PFN_OMSetRenderTargets o_OMSetRenderTargets = nullptr;
PFN_SetPredication o_SetPredication = nullptr;
PFN_ExecuteIndirect o_ExecuteIndirect = nullptr;
PFN_BeginRenderPass o_BeginRenderPass = nullptr;
PFN_EndRenderPass o_EndRenderPass = nullptr;
PFN_SetPipelineState1 o_SetPipelineState1 = nullptr;
PFN_DispatchMesh o_DispatchMesh = nullptr;
PFN_Barrier o_Barrier = nullptr;
PFN_SetProgram o_SetProgram = nullptr;
#ifdef MLDN_CAPTURE
PFN_SetMarker o_SetMarker = nullptr;
PFN_SetMarker o_BeginEvent = nullptr;
PFN_EndEvent o_EndEvent = nullptr;
PFN_ExecuteCommandLists o_ExecuteCommandLists = nullptr;
#endif

// Final releases: up to three Release implementations (resources, command lists, PSOs; a runtime may share one between
// them), each detoured once. The PSOs' is found at the first PSO (making one needs shader code).
constexpr int kReleaseHooks = 3;
PFN_Release o_Release[kReleaseHooks] {};
void* gReleaseEntry[kReleaseHooks] {};
std::mutex gInstallMutex;
bool gInstalled = false;

// The object's last reference: kept alive by a reference of ours while the hooks forget it, then released.
ULONG ObserveRelease(PFN_Release original, IUnknown* object)
{
    if (State::Instance().isShuttingDown || !MlDnHooks::Live())
        return original(object);
    object->AddRef();
    if (original(object) <= 1)
        MlDnHooks::OnObjectRelease(object);
    return original(object);
}

ULONG STDMETHODCALLTYPE hkRelease0(IUnknown* object) { return ObserveRelease(o_Release[0], object); }
ULONG STDMETHODCALLTYPE hkRelease1(IUnknown* object) { return ObserveRelease(o_Release[1], object); }
ULONG STDMETHODCALLTYPE hkRelease2(IUnknown* object) { return ObserveRelease(o_Release[2], object); }
PFN_Release const kReleaseHook[kReleaseHooks] = { hkRelease0, hkRelease1, hkRelease2 };

// A Release implementation (an object's vtable entry 2) detoured unless one of ours is on it already.
void HookRelease(void* entry, const char* what)
{
    if (entry == nullptr)
        return;
    std::scoped_lock lock(gInstallMutex);
    int free = -1;
    for (int i = 0; i < kReleaseHooks; ++i)
    {
        if (gReleaseEntry[i] == entry)
            return;
        if (gReleaseEntry[i] == nullptr && free < 0)
            free = i;
    }
    if (free < 0)
        return;
    gReleaseEntry[free] = entry;
    o_Release[free] = reinterpret_cast<PFN_Release>(entry);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_Release[free], reinterpret_cast<PVOID>(kReleaseHook[free]));
    if (const auto result = DetourTransactionCommit(); result != NO_ERROR)
    {
        LOG_ERROR("[MLDN] game hooks: {} Release not hooked: {:X}", what, result);
        o_Release[free] = nullptr;
    }
}

void NewPso(void* pso)
{
    static std::atomic<bool> hooked { false };   // the PSOs' Release, from the first PSO made
    if (pso != nullptr && !hooked.load(std::memory_order_relaxed) && !hooked.exchange(true))
        HookRelease((*static_cast<void***>(pso))[2], "PSO");
}

// ---- The module's own commands go to the driver past these hooks
void RawBarrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    o_ResourceBarrier != nullptr ? o_ResourceBarrier(list, count, barriers) : list->ResourceBarrier(count, barriers);
}

void RawPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op)
{
    o_SetPredication != nullptr ? o_SetPredication(list, buffer, offset, op) : list->SetPredication(buffer, offset, op);
}

void RawCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src)
{
    o_CopyResource != nullptr ? o_CopyResource(list, dst, src) : list->CopyResource(dst, src);
}

void RawDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
    o_Dispatch != nullptr ? o_Dispatch(list, x, y, z) : list->Dispatch(x, y, z);
}

void RawExecuteIndirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT maxCount,
                        ID3D12Resource* args, UINT64 argsOffset, ID3D12Resource* count, UINT64 countOffset)
{
    if (o_ExecuteIndirect != nullptr)
        o_ExecuteIndirect(list, signature, maxCount, args, argsOffset, count, countOffset);
    else
        list->ExecuteIndirect(signature, maxCount, args, argsOffset, count, countOffset);
}

#ifdef MLDN_CAPTURE
void RawEnhancedBarrier(ID3D12GraphicsCommandList* list, UINT32 groups, const D3D12_BARRIER_GROUP* barrierGroups)
{
    if (o_Barrier != nullptr)
        o_Barrier(reinterpret_cast<ID3D12GraphicsCommandList7*>(list), groups, barrierGroups);
    else if (ComPtr<ID3D12GraphicsCommandList7> list7; SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list7))))
        list7->Barrier(groups, barrierGroups);
}

void RawCopyRegion(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dst,
                   const D3D12_TEXTURE_COPY_LOCATION* src)
{
    if (o_CopyTextureRegion != nullptr)
        o_CopyTextureRegion(list, dst, 0, 0, 0, src, nullptr);
    else
        list->CopyTextureRegion(dst, 0, 0, 0, src, nullptr);
}

// A PIX / plain marker's text: its longest printable run, as 8-bit or 16-bit characters.
std::string MarkerName(const void* data, UINT size)
{
    if (data == nullptr || size == 0)
        return {};
    const auto* bytes = static_cast<const uint8_t*>(data);
    const size_t n = (std::min)(size_t(size), size_t(4096));
    const auto printable = [](uint8_t c) { return c >= 32 && c <= 126; };
    std::string best;
    for (size_t begin = 0; begin < n;)
    {
        while (begin < n && !printable(bytes[begin]))
            ++begin;
        size_t end = begin;
        while (end < n && printable(bytes[end]))
            ++end;
        if (end - begin >= 4 && end - begin > best.size())
            best.assign(reinterpret_cast<const char*>(bytes + begin), end - begin);
        begin = end + 1;
    }
    for (size_t alignment = 0; alignment < 2; ++alignment)
        for (size_t begin = alignment; begin + 1 < n;)
        {
            while (begin + 1 < n && !(printable(bytes[begin]) && bytes[begin + 1] == 0))
                begin += 2;
            std::string candidate;
            size_t end = begin;
            while (end + 1 < n && printable(bytes[end]) && bytes[end + 1] == 0)
            {
                candidate.push_back(char(bytes[end]));
                end += 2;
            }
            if (candidate.size() >= 4 && candidate.size() > best.size())
                best = std::move(candidate);
            begin = end + 2;
        }
    return best;
}
#endif

// ---- The hooks
HRESULT STDMETHODCALLTYPE hkCreateGraphicsPipelineState(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                        REFIID riid, void** pso)
{
    const HRESULT result = o_CreateGraphicsPipelineState(device, desc, riid, pso);
    if (SUCCEEDED(result) && desc != nullptr && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreatePso(static_cast<ID3D12PipelineState*>(*pso), *desc);
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkCreateComputePipelineState(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                       REFIID riid, void** pso)
{
    const HRESULT result = o_CreateComputePipelineState(device, desc, riid, pso);
    if (SUCCEEDED(result) && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreateComputePso(static_cast<ID3D12PipelineState*>(*pso));
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkCreatePipelineState(ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                REFIID riid, void** pso)
{
    const HRESULT result = o_CreatePipelineState(device, desc, riid, pso);
    if (SUCCEEDED(result) && desc != nullptr && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreatePsoStream(static_cast<ID3D12PipelineState*>(*pso), *desc);
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkCreateCommandList(ID3D12Device* device, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                              ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial,
                                              REFIID riid, void** commandList)
{
    const HRESULT result = o_CreateCommandList(device, nodeMask, type, allocator, initial, riid, commandList);
    if (SUCCEEDED(result) && commandList != nullptr && *commandList != nullptr && MlDnHooks::Live())
    {
        // the hooks key lists by their ID3D12GraphicsCommandList pointer (one object: no new reference kept)
        ID3D12GraphicsCommandList* list = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*commandList)->QueryInterface(IID_PPV_ARGS(&list))) && list != nullptr)
        {
            MlDnHooks::OnCreateCommandList(list, initial);
            list->Release();
        }
    }
    return result;
}

void STDMETHODCALLTYPE hkCreateRenderTargetView(ID3D12Device* device, ID3D12Resource* resource,
                                               const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    o_CreateRenderTargetView(device, resource, desc, handle);
    MlDnHooks::OnCreateRtv(device, resource, desc, handle);
}

void STDMETHODCALLTYPE hkCopyDescriptors(ID3D12Device* device, UINT dstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts,
                                        const UINT* dstSizes, UINT srcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts,
                                        const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptors(device, dstRanges, dstStarts, dstSizes, srcRanges, srcStarts, srcSizes, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        MlDnHooks::OnCopyRtvs(device, dstRanges, dstStarts, dstSizes, srcRanges, srcStarts, srcSizes);
}

void STDMETHODCALLTYPE hkCopyDescriptorsSimple(ID3D12Device* device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                              D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptorsSimple(device, count, dst, src, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        MlDnHooks::OnCopyRtvs(device, 1, &dst, &count, 1, &src, &count);
}

HRESULT STDMETHODCALLTYPE hkLoadGraphicsPipeline(ID3D12PipelineLibrary* library, LPCWSTR name,
                                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pso)
{
    const HRESULT result = o_LoadGraphicsPipeline(library, name, desc, riid, pso);
    if (SUCCEEDED(result) && desc != nullptr && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreatePso(static_cast<ID3D12PipelineState*>(*pso), *desc);
        MlDnHooks::OnLibraryPso();
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkLoadComputePipeline(ID3D12PipelineLibrary* library, LPCWSTR name,
                                                const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pso)
{
    const HRESULT result = o_LoadComputePipeline(library, name, desc, riid, pso);
    if (SUCCEEDED(result) && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreateComputePso(static_cast<ID3D12PipelineState*>(*pso));
        MlDnHooks::OnLibraryPso();
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkLoadPipeline(ID3D12PipelineLibrary1* library, LPCWSTR name,
                                         const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pso)
{
    const HRESULT result = o_LoadPipeline(library, name, desc, riid, pso);
    if (SUCCEEDED(result) && desc != nullptr && pso != nullptr && *pso != nullptr && MlDnHooks::Live())
    {
        MlDnHooks::OnCreatePsoStream(static_cast<ID3D12PipelineState*>(*pso), *desc);
        MlDnHooks::OnLibraryPso();
        NewPso(*pso);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hkReset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
                                  ID3D12PipelineState* initial)
{
    const HRESULT result = o_Reset(list, allocator, initial);
    if (SUCCEEDED(result))
        MlDnHooks::OnReset(list, initial);
    return result;
}

void STDMETHODCALLTYPE hkDrawInstanced(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT startVertex,
                                      UINT startInstance)
{
    MlDnHooks::BeforeDraw(list, "DrawInstanced", vertices, instances);
    o_DrawInstanced(list, vertices, instances, startVertex, startInstance);
}

void STDMETHODCALLTYPE hkDrawIndexedInstanced(ID3D12GraphicsCommandList* list, UINT indices, UINT instances,
                                             UINT startIndex, INT baseVertex, UINT startInstance)
{
    MlDnHooks::BeforeDraw(list, "DrawIndexedInstanced", indices, instances);
    o_DrawIndexedInstanced(list, indices, instances, startIndex, baseVertex, startInstance);
}

void STDMETHODCALLTYPE hkDispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z)
{
    MlDnHooks::OnDispatch(list, x, y, z);
    o_Dispatch(list, x, y, z);
    MlDnHooks::AfterCompute(list);
}

void STDMETHODCALLTYPE hkCopyTextureRegion(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dst,
                                          UINT dstX, UINT dstY, UINT dstZ, const D3D12_TEXTURE_COPY_LOCATION* src,
                                          const D3D12_BOX* srcBox)
{
    if (dst != nullptr && src != nullptr)
        MlDnHooks::OnCopy(list, dst->pResource, src->pResource, "CopyTextureRegion",
                          srcBox == nullptr && dstX == 0 && dstY == 0 && dstZ == 0 &&
                              dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                              src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->SubresourceIndex == 0 &&
                              src->SubresourceIndex == 0);
    o_CopyTextureRegion(list, dst, dstX, dstY, dstZ, src, srcBox);
}

void STDMETHODCALLTYPE hkCopyResource(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src)
{
    MlDnHooks::OnCopy(list, dst, src, "CopyResource", true);
    o_CopyResource(list, dst, src);
}

void STDMETHODCALLTYPE hkSetPipelineState(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso)
{
    MlDnHooks::OnSetPso(list, pso);
    o_SetPipelineState(list, pso);
}

void STDMETHODCALLTYPE hkResourceBarrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    MlDnHooks::OnBarrier(list, count, barriers);
    o_ResourceBarrier(list, count, barriers);
}

void STDMETHODCALLTYPE hkOMSetRenderTargets(ID3D12GraphicsCommandList* list, UINT count,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL singleRange,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    MlDnHooks::OnSetRenderTargets(list, count, handles, singleRange);
    o_OMSetRenderTargets(list, count, handles, singleRange, depth);
}

void STDMETHODCALLTYPE hkSetPredication(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, UINT64 offset,
                                       D3D12_PREDICATION_OP op)
{
    MlDnHooks::OnSetPredication(list, buffer, offset, op);
    o_SetPredication(list, buffer, offset, op);
}

void STDMETHODCALLTYPE hkExecuteIndirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT maxCount,
                                        ID3D12Resource* args, UINT64 argsOffset, ID3D12Resource* count, UINT64 countOffset)
{
    MlDnHooks::OnExecuteIndirect(list, signature, maxCount, args, argsOffset, count, countOffset);
    MlDnHooks::BeforeDraw(list, "ExecuteIndirect", maxCount, 0);
    o_ExecuteIndirect(list, signature, maxCount, args, argsOffset, count, countOffset);
    MlDnHooks::AfterCompute(list);
}

void STDMETHODCALLTYPE hkBeginRenderPass(ID3D12GraphicsCommandList4* list, UINT count,
                                        const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                        const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags)
{
    MlDnHooks::OnBeginRenderPass(list, count, rts);
    o_BeginRenderPass(list, count, rts, depth, flags);
}

void STDMETHODCALLTYPE hkEndRenderPass(ID3D12GraphicsCommandList4* list)
{
    MlDnHooks::OnEndRenderPass(list);
    o_EndRenderPass(list);
}

void STDMETHODCALLTYPE hkSetPipelineState1(ID3D12GraphicsCommandList4* list, ID3D12StateObject* stateObject)
{
    MlDnHooks::OnSetStateObject(list, false);
    o_SetPipelineState1(list, stateObject);
}

void STDMETHODCALLTYPE hkDispatchMesh(ID3D12GraphicsCommandList6* list, UINT x, UINT y, UINT z)
{
    MlDnHooks::BeforeDraw(list, "DispatchMesh");
    o_DispatchMesh(list, x, y, z);
}

void STDMETHODCALLTYPE hkBarrier(ID3D12GraphicsCommandList7* list, UINT32 groups, const D3D12_BARRIER_GROUP* barrierGroups)
{
    MlDnHooks::OnEnhancedBarrier(list, groups, barrierGroups);
    o_Barrier(list, groups, barrierGroups);
}

void STDMETHODCALLTYPE hkSetProgram(ID3D12GraphicsCommandList10* list, const D3D12_SET_PROGRAM_DESC* desc)
{
    MlDnHooks::OnSetStateObject(list, true);
    o_SetProgram(list, desc);
}

#ifdef MLDN_CAPTURE
void STDMETHODCALLTYPE hkSetMarker(ID3D12GraphicsCommandList* list, UINT metadata, const void* data, UINT size)
{
    if (MlDnHooks::TraceRecording())
        MlDnHooks::OnMarker(list, 0, MarkerName(data, size));
    o_SetMarker(list, metadata, data, size);
}

void STDMETHODCALLTYPE hkBeginEvent(ID3D12GraphicsCommandList* list, UINT metadata, const void* data, UINT size)
{
    if (MlDnHooks::TraceRecording())
        MlDnHooks::OnMarker(list, +1, MarkerName(data, size));
    o_BeginEvent(list, metadata, data, size);
}

void STDMETHODCALLTYPE hkEndEvent(ID3D12GraphicsCommandList* list)
{
    if (MlDnHooks::TraceRecording())
        MlDnHooks::OnMarker(list, -1, {});
    o_EndEvent(list);
}

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    MlDnHooks::OnExecuteLists(queue, count, lists);
    o_ExecuteCommandLists(queue, count, lists);
}
#endif

struct Detour
{
    PVOID* original;
    PVOID hook;
};

std::vector<Detour> gDetours;   // attached (for the detach)

template <class Fn, class Hook> void Want(std::vector<Detour>& list, Fn& original, void* entry, Hook hook)
{
    original = reinterpret_cast<Fn>(entry);
    if (original != nullptr)
        list.push_back({ reinterpret_cast<PVOID*>(&original), reinterpret_cast<PVOID>(hook) });
}
} // namespace

namespace MlDnHooks
{
void InstallDx12(ID3D12Device* device)
{
    if (device == nullptr)
        return;
    {
        std::scoped_lock lock(gInstallMutex);
        if (gInstalled)
            return;
        gInstalled = true;
    }

    IUnknown* real = nullptr;
    ID3D12Device* realDevice = Util::CheckForRealObject(__FUNCTION__, device, &real) ? static_cast<ID3D12Device*>(real)
                                                                                    : device;
    std::vector<Detour> want;
    void** vt = *reinterpret_cast<void***>(realDevice);
    Want(want, o_CreateGraphicsPipelineState, vt[10], hkCreateGraphicsPipelineState);
    Want(want, o_CreateComputePipelineState, vt[11], hkCreateComputePipelineState);
    Want(want, o_CreateCommandList, vt[12], hkCreateCommandList);
    Want(want, o_CreateRenderTargetView, vt[20], hkCreateRenderTargetView);
    Want(want, o_CopyDescriptors, vt[23], hkCopyDescriptors);
    Want(want, o_CopyDescriptorsSimple, vt[24], hkCopyDescriptorsSimple);
    if (ComPtr<ID3D12Device2> device2; SUCCEEDED(realDevice->QueryInterface(IID_PPV_ARGS(&device2))))
        Want(want, o_CreatePipelineState, (*reinterpret_cast<void***>(device2.Get()))[47], hkCreatePipelineState);

    // A command list of our own: the list entries, the lists' Release
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12GraphicsCommandList* realList = nullptr;
    void* listRelease = nullptr;   // read before the list's first Close (a driver may move it onto a vtable of its own)
    if (SUCCEEDED(realDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(realDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                IID_PPV_ARGS(&list))))
    {
        IUnknown* realL = nullptr;
        realList = Util::CheckForRealObject(__FUNCTION__, list.Get(), &realL)
                       ? static_cast<ID3D12GraphicsCommandList*>(realL)
                       : list.Get();
        void** lvt = *reinterpret_cast<void***>(realList);
        listRelease = lvt[2];
        NoteTrackedList(realList);
        Want(want, o_Reset, lvt[10], hkReset);
        Want(want, o_DrawInstanced, lvt[12], hkDrawInstanced);
        Want(want, o_DrawIndexedInstanced, lvt[13], hkDrawIndexedInstanced);
        Want(want, o_Dispatch, lvt[14], hkDispatch);
        Want(want, o_CopyTextureRegion, lvt[16], hkCopyTextureRegion);
        Want(want, o_CopyResource, lvt[17], hkCopyResource);
        Want(want, o_SetPipelineState, lvt[25], hkSetPipelineState);
        Want(want, o_ResourceBarrier, lvt[26], hkResourceBarrier);
        Want(want, o_OMSetRenderTargets, lvt[46], hkOMSetRenderTargets);
        Want(want, o_SetPredication, lvt[55], hkSetPredication);
        Want(want, o_ExecuteIndirect, lvt[59], hkExecuteIndirect);
#ifdef MLDN_CAPTURE
        Want(want, o_SetMarker, lvt[56], hkSetMarker);
        Want(want, o_BeginEvent, lvt[57], hkBeginEvent);
        Want(want, o_EndEvent, lvt[58], hkEndEvent);
#endif
        if (ComPtr<ID3D12GraphicsCommandList4> list4; SUCCEEDED(realList->QueryInterface(IID_PPV_ARGS(&list4))))
        {
            void** vt4 = *reinterpret_cast<void***>(list4.Get());
            Want(want, o_BeginRenderPass, vt4[68], hkBeginRenderPass);
            Want(want, o_EndRenderPass, vt4[69], hkEndRenderPass);
            Want(want, o_SetPipelineState1, vt4[75], hkSetPipelineState1);
        }
        if (ComPtr<ID3D12GraphicsCommandList6> list6; SUCCEEDED(realList->QueryInterface(IID_PPV_ARGS(&list6))))
            Want(want, o_DispatchMesh, (*reinterpret_cast<void***>(list6.Get()))[79], hkDispatchMesh);
        if (ComPtr<ID3D12GraphicsCommandList7> list7; SUCCEEDED(realList->QueryInterface(IID_PPV_ARGS(&list7))))
            Want(want, o_Barrier, (*reinterpret_cast<void***>(list7.Get()))[80], hkBarrier);
        if (ComPtr<ID3D12GraphicsCommandList10> list10; SUCCEEDED(realList->QueryInterface(IID_PPV_ARGS(&list10))))
            Want(want, o_SetProgram, (*reinterpret_cast<void***>(list10.Get()))[84], hkSetProgram);
        realList->Close();
    }

    // Pipeline library loads (PSO caches): their blend states too
    ComPtr<ID3D12Device1> device1;
    ComPtr<ID3D12PipelineLibrary> library;
    if (SUCCEEDED(realDevice->QueryInterface(IID_PPV_ARGS(&device1))) &&
        SUCCEEDED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library))))
    {
        void** pvt = *reinterpret_cast<void***>(library.Get());
        Want(want, o_LoadGraphicsPipeline, pvt[9], hkLoadGraphicsPipeline);
        Want(want, o_LoadComputePipeline, pvt[10], hkLoadComputePipeline);
        if (ComPtr<ID3D12PipelineLibrary1> library1; SUCCEEDED(library.As(&library1)))
            Want(want, o_LoadPipeline, (*reinterpret_cast<void***>(library1.Get()))[13], hkLoadPipeline);
    }

#ifdef MLDN_CAPTURE
    // The frame dump's submission order
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (ComPtr<ID3D12CommandQueue> queue; SUCCEEDED(realDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))))
        Want(want, o_ExecuteCommandLists, (*reinterpret_cast<void***>(queue.Get()))[10], hkExecuteCommandLists);
#endif

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    for (const Detour& d : want)
        DetourAttach(d.original, d.hook);
    const auto result = DetourTransactionCommit();
    if (result != NO_ERROR)
    {
        LOG_ERROR("[MLDN] game hooks: the tracking hooks failed: {:X}", result);
        for (const Detour& d : want)
            *d.original = nullptr;
    }
    else
        gDetours = std::move(want);

    // Final releases: resources (a buffer of our own), command lists (ours)
    if (result == NO_ERROR)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (ComPtr<ID3D12Resource> buffer; SUCCEEDED(realDevice->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))))
            HookRelease((*reinterpret_cast<void***>(buffer.Get()))[2], "resource");
        HookRelease(listRelease, "command list");
    }

    SetRawFns(RawBarrier, RawPredication, RawCopy);
    SetRawComputeFns(RawDispatch, RawExecuteIndirect);
#ifdef MLDN_CAPTURE
    SetRawDumpFns(RawEnhancedBarrier, RawCopyRegion);
#endif
    const bool live = result == NO_ERROR && o_CreateRenderTargetView != nullptr &&
                      o_CreateGraphicsPipelineState != nullptr && o_OMSetRenderTargets != nullptr &&
                      o_DrawInstanced != nullptr && o_DrawIndexedInstanced != nullptr && o_ResourceBarrier != nullptr &&
                      o_SetPipelineState != nullptr && o_Reset != nullptr;
    LOG_INFO("[MLDN] game hooks: {} tracking hooks attached (ExecuteIndirect {}, render passes {}, enhanced barriers {}, "
             "pipeline library {}, SetPipelineState1 {}, DispatchMesh {}, SetProgram {})",
             gDetours.size(), o_ExecuteIndirect != nullptr, o_BeginRenderPass != nullptr, o_Barrier != nullptr,
             o_LoadGraphicsPipeline != nullptr, o_SetPipelineState1 != nullptr, o_DispatchMesh != nullptr,
             o_SetProgram != nullptr);
    SetHooksLive(live);
}

void UninstallDx12()
{
    std::scoped_lock lock(gInstallMutex);
    if (gDetours.empty() && o_Release[0] == nullptr)
        return;
    SetHooksLive(false);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    for (auto it = gDetours.rbegin(); it != gDetours.rend(); ++it)
        DetourDetach(it->original, it->hook);
    for (int i = kReleaseHooks - 1; i >= 0; --i)
        if (o_Release[i] != nullptr)
            DetourDetach(&(PVOID&) o_Release[i], reinterpret_cast<PVOID>(kReleaseHook[i]));
    if (const auto result = DetourTransactionCommit(); result != NO_ERROR)
        LOG_ERROR("[MLDN] game hooks: the tracking hooks could not be taken out: {:X}", result);
    gDetours.clear();
}
} // namespace MlDnHooks
