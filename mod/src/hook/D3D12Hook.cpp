#include "hook/D3D12Hook.h"
#include <cwchar>
#include "hook/RenderDragonSplice.h"
#include "interop/BedrockHostApiV3.h"
#include "interop/InteropHost.h"
#include "dxr/ActorGeometryCapture.h"
#include "core/AsyncLogger.h"
#include "core/BiomeAtmosphere.h"
#include "core/CloudShapeStore.h"
#include "core/FrameTelemetry.h"
#include "core/LogDir.h"
#include "core/SettingsStore.h"
#include "hook/RenderDragonDumper.h"
#include "hook/RenderDragonFrontend.h"
#include "hook/SimpleGBufferFrontend.h"
#include "terrain/TerrainAtlasCapture.h"
#include "overlay/ImGuiOverlay.h"

#include <MinHook.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <wrl/client.h>

namespace vibrantpt::hook {

namespace {

constexpr size_t kIdxFactoryCreateSwapChain            = 10;
constexpr size_t kIdxFactoryCreateSwapChainForHwnd     = 15;
constexpr size_t kIdxFactoryCreateSwapChainForCoreWnd  = 16;

constexpr size_t kIdxDeviceCreateGraphicsPso           = 10;
constexpr size_t kIdxDeviceCreateComputePso            = 11;
constexpr size_t kIdxDevice2CreatePipelineState        = 47;
constexpr size_t kIdxDeviceCreateCommandList           = 12;
constexpr size_t kIdxDeviceCreateCBV                   = 17;
constexpr size_t kIdxDeviceCreateSRV                   = 18;
constexpr size_t kIdxDeviceCreateRTV                   = 20;
constexpr size_t kIdxDeviceCreateDSV                   = 21;
constexpr size_t kIdxDeviceCopyDescriptors             = 23;
constexpr size_t kIdxDeviceCopyDescriptorsSimple       = 24;
constexpr size_t kIdxDeviceCreateCommitted             = 27;

constexpr size_t kIdxCmdQueueExecuteCommandLists       = 10;

constexpr size_t kIdxCmdListReset                      = 10;
constexpr size_t kIdxCmdListDrawInstanced              = 12;
constexpr size_t kIdxCmdListDrawIndexedInstanced       = 13;
constexpr size_t kIdxCmdListDispatch                   = 14;
constexpr size_t kIdxCmdListCopyTextureRegion          = 16;
constexpr size_t kIdxCmdListOMSetStencilRef            = 24;
constexpr size_t kIdxCmdListSetPipelineState            = 25;
constexpr size_t kIdxCmdListResourceBarrier            = 26;
constexpr size_t kIdxCmdListSetDescriptorHeaps         = 28;
constexpr size_t kIdxCmdListSetGraphicsRootSig         = 30;
constexpr size_t kIdxCmdListSetGraphicsRootDescTable   = 32;
constexpr size_t kIdxCmdListSetGraphicsRootCbv         = 38;
constexpr size_t kIdxCmdListIASetIndexBuffer           = 43;
constexpr size_t kIdxCmdListIASetVertexBuffers         = 44;
constexpr size_t kIdxCmdListOMSetRenderTargets         = 46;

constexpr size_t kIdxSwapChainPresent                  = 8;
constexpr size_t kIdxSwapChainResizeBuffers            = 13;
constexpr size_t kIdxSwapChainResizeBuffers1           = 39;

bool IsSwapchainBuffer(const std::vector<ID3D12Resource*>& backbuffers, ID3D12Resource* res) noexcept {
    return res != nullptr &&
           std::find(backbuffers.begin(), backbuffers.end(), res) != backbuffers.end();
}

void QueryLocalVramMb(ID3D12Device* dev, uint32_t& outUsedMb, uint32_t& outBudgetMb) noexcept {
    core::FrameTelemetry::QueryLocalVramMb(dev, outUsedMb, outBudgetMb);
}

void ReleaseCachedVramAdapter() noexcept {
    core::FrameTelemetry::ReleaseCachedVramAdapter();
}

std::atomic<bool> g_MinHookInitialized{ false };
std::unordered_map<ID3D12Resource*, DXGI_FORMAT> g_PromotedDepthOrigFmt;

const char* GetTempCaptureTriggerPath() {
    static std::string sPath = []() {
        char tmp[MAX_PATH]{};
        const DWORD n = core::GetLogDirA(MAX_PATH, tmp);
        return (n > 0u) ? (std::string(tmp, n) + "vibrantpt_capture.txt") : std::string("vibrantpt_capture.txt");
    }();
    return sPath.c_str();
}

const char* GetTempBenchTriggerPath() {
    static std::string sPath = []() {
        char tmp[MAX_PATH]{};
        const DWORD n = core::GetLogDirA(MAX_PATH, tmp);
        return (n > 0u) ? (std::string(tmp, n) + "vibrantpt_bench.txt") : std::string("vibrantpt_bench.txt");
    }();
    return sPath.c_str();
}

} // namespace

extern uint64_t g_LastAppliedSettingsRev;

bool D3D12Runtime::InstallSingleHook(void* target, void* detour, void** outOriginal) {
    if (target == nullptr || detour == nullptr || outOriginal == nullptr) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const auto& existing : mInstalledHooks) {
            if (existing.target == target && existing.detour == detour) {
                return true;
            }
        }
    }

    if (!g_MinHookInitialized.load(std::memory_order_acquire)) {
        const MH_STATUS initSt = MH_Initialize();
        if (initSt == MH_OK || initSt == MH_ERROR_ALREADY_INITIALIZED) {
            g_MinHookInitialized.store(true, std::memory_order_release);
        } else {
            return false;
        }
    }

    const MH_STATUS cr = MH_CreateHook(target, detour, outOriginal);
    if (cr != MH_OK && cr != MH_ERROR_ALREADY_CREATED) {
        return false;
    }
    const MH_STATUS en = MH_EnableHook(target);
    if (en != MH_OK && en != MH_ERROR_ENABLED) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    mInstalledHooks.push_back(InstalledHook{ target, detour });
    return true;
}

bool D3D12Runtime::Install(
    dlss::StreamlineManager* streamline,
    ResourceStateTracker*    stateTracker,
    const PlatformServices&  services,
    bool                     allowLoadLibrary
) {
    mStreamline   = streamline;
    mStateTracker = stateTracker;
    mServices     = services;

    // Initialize standalone JSON settings store (migrating shaderpack.txt once on first launch)
    std::filesystem::path modDir;
    if (streamline != nullptr && !streamline->PluginDirectory().empty()) {
        modDir = streamline->PluginDirectory();
    } else {
        HMODULE selfMod = nullptr;
        wchar_t dllPath[MAX_PATH]{};
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&D3D12Runtime::Instance),
                &selfMod) &&
            GetModuleFileNameW(selfMod, dllPath, MAX_PATH) > 0u) {
            modDir = std::filesystem::path(dllPath).parent_path();
        }
    }
    if (!modDir.empty()) {
        core::SettingsStore::Instance().Initialize(modDir);
        core::BiomeArchetypeStore::Instance().Initialize(modDir);
        core::CloudShapeStore::Instance().Initialize(modDir);
    }
    if (g_PostStartQpc.QuadPart == 0) {
        QueryPerformanceCounter(&g_PostStartQpc);
    }

    if (mOrigD3D12CreateDevice != nullptr &&
        mOrigCreateDXGIFactory1 != nullptr &&
        mOrigCreateDXGIFactory2 != nullptr) {
        mInstalled = true;
        return true;
    }

    if (mServices.logInfo) mServices.logInfo("[VibrantPT] D3D12Runtime::Install begin");

    HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
    if (d3d12Mod == nullptr && allowLoadLibrary) {
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
    }
    HMODULE dxgiMod = GetModuleHandleW(L"dxgi.dll");
    if (dxgiMod == nullptr && allowLoadLibrary) {
        dxgiMod = LoadLibraryW(L"dxgi.dll");
    }

    void* pD3D12CreateDevice  = d3d12Mod ? reinterpret_cast<void*>(GetProcAddress(d3d12Mod, "D3D12CreateDevice")) : nullptr;
    void* pCreateDXGIFactory1 = dxgiMod ? reinterpret_cast<void*>(GetProcAddress(dxgiMod, "CreateDXGIFactory1")) : nullptr;
    void* pCreateDXGIFactory2 = dxgiMod ? reinterpret_cast<void*>(GetProcAddress(dxgiMod, "CreateDXGIFactory2")) : nullptr;

    bool anyHooked = mInstalled;
    if (pD3D12CreateDevice != nullptr && mOrigD3D12CreateDevice == nullptr) {
        if (mServices.logInfo) mServices.logInfo("[VibrantPT] Hooking D3D12CreateDevice");
        anyHooked |= InstallSingleHook(pD3D12CreateDevice, reinterpret_cast<void*>(&HookD3D12CreateDevice), reinterpret_cast<void**>(&mOrigD3D12CreateDevice));
    }
    if (pCreateDXGIFactory1 != nullptr && mOrigCreateDXGIFactory1 == nullptr) {
        if (mServices.logInfo) mServices.logInfo("[VibrantPT] Hooking CreateDXGIFactory1");
        anyHooked |= InstallSingleHook(pCreateDXGIFactory1, reinterpret_cast<void*>(&HookCreateDXGIFactory1), reinterpret_cast<void**>(&mOrigCreateDXGIFactory1));
    }
    if (pCreateDXGIFactory2 != nullptr && mOrigCreateDXGIFactory2 == nullptr) {
        if (mServices.logInfo) mServices.logInfo("[VibrantPT] Hooking CreateDXGIFactory2");
        anyHooked |= InstallSingleHook(pCreateDXGIFactory2, reinterpret_cast<void*>(&HookCreateDXGIFactory2), reinterpret_cast<void**>(&mOrigCreateDXGIFactory2));
    }

    if (mServices.logInfo) mServices.logInfo("[VibrantPT] D3D12Runtime::Install end");

    mInstalled = anyHooked;
    return mInstalled;
}

void D3D12Runtime::Uninstall() {
    if (IsProcessTerminating()) {
        // Alt-F4 / ExitProcess: skip D3D12 COM Release() and MinHook teardown under the Loader Lock.
        interop::InteropHost::Instance().NotifyShutdown(true);
        overlay::ImGuiOverlay::Instance().Shutdown(true);
        mInstalled = false;
        return;
    }

    // G-02: Drain all in-flight GPU work before tearing down interop, overlay, and passes.
    {
        ID3D12Device*       flushDev = nullptr;
        ID3D12CommandQueue* flushQ   = nullptr;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            flushDev = mDevice;
            flushQ   = mCommandQueue;
        }
        FlushCommandQueueIdle(flushDev, flushQ);
    }

    interop::InteropHost::Instance().NotifyShutdown(false);
    overlay::ImGuiOverlay::Instance().Shutdown(false);
    g_FinalPostPass.Shutdown();
    ReleaseCachedVramAdapter();
    ReleaseProfilerAndCaptureResources();
    ReleaseRdSpliceResources();

    std::vector<InstalledHook> toRemove;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mInstalled) {
            return;
        }
        toRemove = std::move(mInstalledHooks);
        mInstalledHooks.clear();
        mRtvToResource.clear();
        mDsvToResource.clear();
        mTrackedResourceStates.clear();
        ClearAllCmdListShards();
        core::FrameTelemetry::Instance().ReleaseResources();
        core::AsyncLogger::Instance().Shutdown(IsProcessTerminating());
        mSwapchainBackbuffers.clear();
        mHdrRgba16fTargets.clear();
        mFrameRes               = {};
        mDevice                 = nullptr;
        mCommandQueue           = nullptr;
        mSwapChain.Reset();
        mTlasResource           = nullptr;
        mLastRgba16fToSrv       = nullptr;
        mGbufferSeenThisFrame     = false;
        mDlssEvaluatedThisFrame   = false;
        g_HasLatchedGbufferCamera = false;
        g_PendingCamQueue.clear();
        g_DeferredOpaqueDepths.clear();
        g_HasHdrRgba16fBurst       = false;
        g_LastHdrRgba16fBurstFrame = 0ull;
        g_DownsamplePass.Shutdown();
        g_RdUnpackPass.Shutdown();
        g_LastAppliedSettingsRev = 0ull;
        g_LoggedDlssMode  = sl::DLSSMode::eCount;
        mRtvDescriptorSize      = 0u;
        mLastSwapW              = 0u;
        mLastSwapH              = 0u;
        mFramesSinceCamera      = 0u;
        mFramesSinceCamPush     = 0u;
        mCalibTextureCount      = 0u;
        mCalibLinesInFrame      = 0u;
        mDeviceAttached         = false;
        mDeviceReadyFired       = false;
        mCameraUpdated          = false;
        mLastDlssOk             = false;
        mCalibCameraLogged      = false;
        mCalibCapturing         = false;
        mCalibFrameDone         = false;
        mCalibExecLogged        = false;
        mInstalled              = false;
    }

    if (g_MinHookInitialized.load(std::memory_order_acquire)) {
        for (auto it = toRemove.rbegin(); it != toRemove.rend(); ++it) {
            MH_DisableHook(it->target);
            MH_RemoveHook(it->target);
        }
        MH_Uninitialize();
        g_MinHookInitialized.store(false, std::memory_order_release);
    }

    mFactoryHooksAttempted.store(false);
    mDeviceHooksAttempted.store(false);
    mCmdQueueHooksAttempted.store(false);
    mCmdListHooksAttempted.store(false);
    mSwapChainHooksAttempted.store(false);
    RenderDragonDumper::Instance().Shutdown();
    RenderDragonFrontend::Instance().OnBeforeResize();
}

void D3D12Runtime::LazyHookFactory(IUnknown* factoryUnknown) {
    if (factoryUnknown == nullptr || mFactoryHooksAttempted.exchange(true)) {
        return;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
    if (SUCCEEDED(factoryUnknown->QueryInterface(IID_PPV_ARGS(&factory2)))) {
        void** vtbl = *reinterpret_cast<void***>(factory2.Get());
        InstallSingleHook(vtbl[kIdxFactoryCreateSwapChain], reinterpret_cast<void*>(&HookCreateSwapChain), reinterpret_cast<void**>(&mOrigCreateSwapChain));
        InstallSingleHook(vtbl[kIdxFactoryCreateSwapChainForHwnd], reinterpret_cast<void*>(&HookCreateSwapChainForHwnd), reinterpret_cast<void**>(&mOrigCreateSwapChainForHwnd));
        InstallSingleHook(vtbl[kIdxFactoryCreateSwapChainForCoreWnd], reinterpret_cast<void*>(&HookCreateSwapChainForCoreWindow), reinterpret_cast<void**>(&mOrigCreateSwapChainForCoreWnd));
        if (mServices.logInfo != nullptr) {
            mServices.logInfo("VibrantPT: DXGI factory swapchain hooks installed");
        }
    } else {
        mFactoryHooksAttempted.store(false);
    }
}

void D3D12Runtime::LazyHookDevice(ID3D12Device* device) {
    if (device == nullptr || mDeviceHooksAttempted.exchange(true)) {
        return;
    }

    RenderDragonFrontend::Instance().InitializeOnce();

    mRtvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    mDsvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    mCbvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    void** vtbl = *reinterpret_cast<void***>(device);
    InstallSingleHook(vtbl[kIdxDeviceCreateGraphicsPso], reinterpret_cast<void*>(&HookCreateGraphicsPipelineState), reinterpret_cast<void**>(&mOrigCreateGraphicsPso));
    InstallSingleHook(vtbl[kIdxDeviceCreateComputePso], reinterpret_cast<void*>(&HookCreateComputePipelineState), reinterpret_cast<void**>(&mOrigCreateComputePso));
    InstallSingleHook(vtbl[kIdxDeviceCreateCommandList], reinterpret_cast<void*>(&HookCreateCommandList), reinterpret_cast<void**>(&mOrigCreateCommandList));
    InstallSingleHook(vtbl[kIdxDeviceCreateCBV], reinterpret_cast<void*>(&HookCreateConstantBufferView), reinterpret_cast<void**>(&mOrigCreateCbv));
    InstallSingleHook(vtbl[kIdxDeviceCreateSRV], reinterpret_cast<void*>(&HookCreateShaderResourceView), reinterpret_cast<void**>(&mOrigCreateShaderResourceView));
    InstallSingleHook(vtbl[kIdxDeviceCreateRTV], reinterpret_cast<void*>(&HookCreateRenderTargetView), reinterpret_cast<void**>(&mOrigCreateRenderTargetView));
    InstallSingleHook(vtbl[kIdxDeviceCreateDSV], reinterpret_cast<void*>(&HookCreateDepthStencilView), reinterpret_cast<void**>(&mOrigCreateDepthStencilView));
    InstallSingleHook(vtbl[kIdxDeviceCopyDescriptors], reinterpret_cast<void*>(&HookCopyDescriptors), reinterpret_cast<void**>(&mOrigCopyDescriptors));
    InstallSingleHook(vtbl[kIdxDeviceCopyDescriptorsSimple], reinterpret_cast<void*>(&HookCopyDescriptorsSimple), reinterpret_cast<void**>(&mOrigCopyDescriptorsSimple));
    InstallSingleHook(vtbl[kIdxDeviceCreateCommitted], reinterpret_cast<void*>(&HookCreateCommittedResource), reinterpret_cast<void**>(&mOrigCreateCommittedResource));
    Microsoft::WRL::ComPtr<ID3D12Device2> dev2;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2 != nullptr) {
        void** vtbl2 = *reinterpret_cast<void***>(dev2.Get());
        InstallSingleHook(vtbl2[kIdxDevice2CreatePipelineState], reinterpret_cast<void*>(&HookCreatePipelineState), reinterpret_cast<void**>(&mOrigCreatePipelineState));
    }

    if (mServices.logInfo != nullptr) {
        mServices.logInfo("VibrantPT: ID3D12Device hooks installed");
    }
    terrain::TerrainAtlasCapture::Instance().Initialize(device);
    SimpleGBufferFrontend::Instance().Initialize(device);
}

void D3D12Runtime::LazyHookCommandQueue(ID3D12CommandQueue* queue) {
    if (queue == nullptr || mCmdQueueHooksAttempted.exchange(true)) {
        return;
    }
    void** vtbl = *reinterpret_cast<void***>(queue);
    InstallSingleHook(
        vtbl[kIdxCmdQueueExecuteCommandLists],
        reinterpret_cast<void*>(&HookExecuteCommandLists),
        reinterpret_cast<void**>(&mOrigExecuteCommandLists)
    );
    if (mServices.logInfo != nullptr) {
        mServices.logInfo("VibrantPT: ID3D12CommandQueue ExecuteCommandLists hook installed");
    }
}

void D3D12Runtime::LazyHookCommandList(ID3D12GraphicsCommandList* cmdList) {
    if (cmdList == nullptr || mCmdListHooksAttempted.exchange(true)) {
        return;
    }

    void** vtbl = *reinterpret_cast<void***>(cmdList);
    InstallSingleHook(vtbl[kIdxCmdListReset], reinterpret_cast<void*>(&HookCmdListReset), reinterpret_cast<void**>(&mOrigCmdListReset));
    InstallSingleHook(vtbl[kIdxCmdListDrawInstanced], reinterpret_cast<void*>(&HookDrawInstanced), reinterpret_cast<void**>(&mOrigDrawInstanced));
    InstallSingleHook(vtbl[kIdxCmdListDrawIndexedInstanced], reinterpret_cast<void*>(&HookDrawIndexedInstanced), reinterpret_cast<void**>(&mOrigDrawIndexedInstanced));
    InstallSingleHook(vtbl[kIdxCmdListDispatch], reinterpret_cast<void*>(&HookDispatch), reinterpret_cast<void**>(&mOrigDispatch));
    InstallSingleHook(vtbl[kIdxCmdListCopyTextureRegion], reinterpret_cast<void*>(&HookCopyTextureRegion), reinterpret_cast<void**>(&mOrigCopyTextureRegion));
    InstallSingleHook(vtbl[kIdxCmdListOMSetStencilRef], reinterpret_cast<void*>(&HookOMSetStencilRef), reinterpret_cast<void**>(&mOrigOMSetStencilRef));
    InstallSingleHook(vtbl[kIdxCmdListSetPipelineState], reinterpret_cast<void*>(&HookSetPipelineState), reinterpret_cast<void**>(&mOrigSetPipelineState));
    InstallSingleHook(vtbl[kIdxCmdListResourceBarrier], reinterpret_cast<void*>(&HookResourceBarrier), reinterpret_cast<void**>(&mOrigResourceBarrier));
    InstallSingleHook(vtbl[kIdxCmdListSetDescriptorHeaps], reinterpret_cast<void*>(&HookSetDescriptorHeaps), reinterpret_cast<void**>(&mOrigSetDescriptorHeaps));
    InstallSingleHook(vtbl[kIdxCmdListSetGraphicsRootSig], reinterpret_cast<void*>(&HookSetGraphicsRootSignature), reinterpret_cast<void**>(&mOrigSetGraphicsRootSignature));
    InstallSingleHook(vtbl[kIdxCmdListSetGraphicsRootDescTable], reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable), reinterpret_cast<void**>(&mOrigSetGraphicsRootDescriptorTable));
    InstallSingleHook(vtbl[kIdxCmdListSetGraphicsRootCbv], reinterpret_cast<void*>(&HookSetGraphicsRootConstantBufferView), reinterpret_cast<void**>(&mOrigSetGraphicsRootConstantBufferView));
    InstallSingleHook(vtbl[kIdxCmdListIASetIndexBuffer], reinterpret_cast<void*>(&HookIASetIndexBuffer), reinterpret_cast<void**>(&mOrigIASetIndexBuffer));
    InstallSingleHook(vtbl[kIdxCmdListIASetVertexBuffers], reinterpret_cast<void*>(&HookIASetVertexBuffers), reinterpret_cast<void**>(&mOrigIASetVertexBuffers));
    InstallSingleHook(vtbl[kIdxCmdListOMSetRenderTargets], reinterpret_cast<void*>(&HookOMSetRenderTargets), reinterpret_cast<void**>(&mOrigOMSetRenderTargets));
    InstallSingleHook(vtbl[47], reinterpret_cast<void*>(&HookClearDepthStencilView), reinterpret_cast<void**>(&mOrigClearDepthStencilView));

    if (mServices.logInfo != nullptr) {
        mServices.logInfo("VibrantPT: ID3D12GraphicsCommandList hooks installed");
    }
}

void D3D12Runtime::LazyHookSwapChain(IDXGISwapChain* swapChain) {
    if (swapChain == nullptr || mSwapChainHooksAttempted.exchange(true)) {
        return;
    }

    void** vtbl = *reinterpret_cast<void***>(swapChain);
    InstallSingleHook(vtbl[kIdxSwapChainPresent], reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&mOrigPresent));
    InstallSingleHook(vtbl[kIdxSwapChainResizeBuffers], reinterpret_cast<void*>(&HookResizeBuffers), reinterpret_cast<void**>(&mOrigResizeBuffers));
    Microsoft::WRL::ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&sc2))) && sc2) { void** vt2 = *reinterpret_cast<void***>(sc2.Get()); InstallSingleHook(vt2[31], reinterpret_cast<void*>(&HookSetMaximumFrameLatency), reinterpret_cast<void**>(&mOrigSetMaxFrameLatency)); }
    Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
        void** vtbl3 = *reinterpret_cast<void***>(sc3.Get());
        InstallSingleHook(vtbl3[kIdxSwapChainResizeBuffers1], reinterpret_cast<void*>(&HookResizeBuffers1), reinterpret_cast<void**>(&mOrigResizeBuffers1));
    }
    ApplySwapChainMaxFrameLatency(swapChain, static_cast<uint32_t>(std::clamp(core::SettingsStore::Instance().Snapshot().maxFrameLatency, 1, 3)));

    if (mServices.logInfo != nullptr) {
        mServices.logInfo("VibrantPT: IDXGISwapChain Present/ResizeBuffers hooks installed");
    }
}


D3D12_CPU_DESCRIPTOR_HANDLE D3D12Runtime::ResolveRtvHandle(
    const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
    UINT                               index,
    BOOL                               isSingleRange
) const noexcept {
    if (handles == nullptr) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
    }
    if (!isSingleRange) {
        return handles[index];
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = handles[0];
    h.ptr += static_cast<SIZE_T>(index) * static_cast<SIZE_T>(mRtvDescriptorSize);
    return h;
}

void D3D12Runtime::ClassifyAndTrackResource(
    ID3D12Resource*            res,
    const D3D12_RESOURCE_DESC& desc,
    D3D12_RESOURCE_STATES      initialState
) {
    if (res == nullptr || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !mCameraUpdated) {
        return;
    }

    const uint32_t w = static_cast<uint32_t>(desc.Width);
    const uint32_t h = desc.Height;
    if (w < 640u || h < 360u || w == h) {
        return;
    }

    const bool isRT = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool isDS = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (!isRT && !isDS) {
        return;
    }

    const bool isMainColorFmt =
        (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
         desc.Format == DXGI_FORMAT_R16G16_FLOAT);

    // Replace any pre-world QueryOptimalSettings guess once RenderDragon's actual in-world RTs appear
    if (isRT && isMainColorFmt && initialState == D3D12_RESOURCE_STATE_RENDER_TARGET &&
        (mFrameRes.outputWidth == 0u || w <= mFrameRes.outputWidth) &&
        ((mFrameRes.colortex1 == nullptr && mFrameRes.colortex4 == nullptr) ||
         (desc.Format == DXGI_FORMAT_R16G16_FLOAT && mFrameRes.colortex4 == nullptr))) {
        mFrameRes.renderWidth  = w;
        mFrameRes.renderHeight = h;
    }

    // Native swapchain resolution RGBA16F render target -> colortex5 (when render != output)
    if (isRT && desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        initialState == D3D12_RESOURCE_STATE_RENDER_TARGET &&
        mFrameRes.renderWidth > 0u && mFrameRes.outputWidth > 0u &&
        mFrameRes.renderWidth != mFrameRes.outputWidth &&
        w == mFrameRes.outputWidth && h == mFrameRes.outputHeight) {
        mFrameRes.colortex5 = res;
        return;
    }

    if (w != mFrameRes.renderWidth || h != mFrameRes.renderHeight) {
        return;
    }

    const bool isDepthFmt =
        (desc.Format == DXGI_FORMAT_R32_TYPELESS ||
         desc.Format == DXGI_FORMAT_D32_FLOAT ||
         desc.Format == DXGI_FORMAT_R24G8_TYPELESS ||
         desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT);

    if (isDS && isDepthFmt) {
        if (mFrameRes.depthtex0 == nullptr || initialState == D3D12_RESOURCE_STATE_DEPTH_WRITE) {
            mFrameRes.depthtex0 = res;
        }
    } else if (isRT && desc.Format == DXGI_FORMAT_R16G16_FLOAT) {
        mFrameRes.colortex4 = res;
    }
    // Note: colortex0/1/2/3/5 are bound authoritatively in HookOMSetRenderTargets once RenderDragon's
    // exact (RGBA8, RGBA8, RGBA16F, RG16F) G-buffer pass executes; avoid guessing ping-pong pairs here.
}

void D3D12Runtime::RegisterRTV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res) {
    if (res == nullptr) {
        return;
    }
    mRtvToResource[handle.ptr] = res;
    auto it = mTrackedResourceStates.find(res);
    const D3D12_RESOURCE_STATES st =
        (it != mTrackedResourceStates.end()) ? it->second : D3D12_RESOURCE_STATE_COMMON;
    ClassifyAndTrackResource(res, res->GetDesc(), st);
}

void D3D12Runtime::RegisterDSV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res) {
    if (res == nullptr) {
        return;
    }
    mDsvToResource[handle.ptr] = res;
    auto it = mTrackedResourceStates.find(res);
    const D3D12_RESOURCE_STATES st =
        (it != mTrackedResourceStates.end()) ? it->second : D3D12_RESOURCE_STATE_COMMON;
    ClassifyAndTrackResource(res, res->GetDesc(), st);
}

void D3D12Runtime::RestoreCommandListState(ID3D12GraphicsCommandList* cmdList, const CommandListState& state) {
    if (cmdList == nullptr) {
        return;
    }
    ScopedInternalGuard guard;
    if (state.descriptorHeapCount > 0u && mOrigSetDescriptorHeaps != nullptr) {
        mOrigSetDescriptorHeaps(cmdList, state.descriptorHeapCount, state.descriptorHeaps);
    }
    if (state.pipelineState != nullptr && mOrigSetPipelineState != nullptr) {
        mOrigSetPipelineState(cmdList, state.pipelineState);
    }
    if (state.graphicsRootSig != nullptr && mOrigSetGraphicsRootSignature != nullptr) {
        mOrigSetGraphicsRootSignature(cmdList, state.graphicsRootSig);
        if (mOrigSetGraphicsRootDescriptorTable != nullptr) {
            for (const auto& [paramIdx, gpuHandle] : state.graphicsRootTables) {
                mOrigSetGraphicsRootDescriptorTable(cmdList, paramIdx, gpuHandle);
            }
        }
        if (mOrigSetGraphicsRootConstantBufferView != nullptr) {
            for (const auto& [paramIdx, gpuAddr] : state.graphicsRootCbvs) {
                mOrigSetGraphicsRootConstantBufferView(cmdList, paramIdx, gpuAddr);
            }
        }
    }
}


void D3D12Runtime::ReleaseProfilerAndCaptureResources() noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    mCaptureActive        = false;
    mCaptureDumpHdr       = false;
    mHdrCopiedThisFrame   = false;
    mBenchActive          = false;
    mActiveTsFrameValid   = false;
    mActiveTsCmdList      = nullptr;
    for (uint32_t i = 0u; i < kTimestampRingSlots; ++i) {
        mTsSlotExecuted[i] = false;
        mTsSlotHasFinal[i] = false;
    }

    mTimestampHeap.Reset();
    mTimestampReadback.Reset();
    mGpuTimestampFreq = 0ull;

    mCaptureCmdList.Reset();
    mCaptureAllocator.Reset();
    mCaptureFence.Reset();
    if (mCaptureFenceEvent != nullptr) {
        CloseHandle(mCaptureFenceEvent);
        mCaptureFenceEvent = nullptr;
    }
    mCaptureReadback.Reset();
    mCaptureReadbackBytes = 0ull;
    mHdrReadbackC0.Reset();
    mHdrBytesC0 = 0ull;
    mHdrReadbackC5.Reset();
    mHdrBytesC5 = 0ull;
}

bool D3D12Runtime::EnsureTimestampResources() noexcept {
    if (mTimestampHeap && mTimestampReadback && mGpuTimestampFreq > 0ull) {
        return true;
    }
    if (mDevice == nullptr || mCommandQueue == nullptr) {
        return false;
    }

    UINT64 freq = 0ull;
    if (FAILED(mCommandQueue->GetTimestampFrequency(&freq)) || freq == 0ull) {
        return false;
    }

    D3D12_QUERY_HEAP_DESC qhDesc{};
    qhDesc.Type     = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhDesc.Count    = kTimestampRingSlots * kQueriesPerSlot;
    qhDesc.NodeMask = 0u;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    if (FAILED(mDevice->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&heap)))) {
        return false;
    }

    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width            = static_cast<UINT64>(kTimestampRingSlots * kQueriesPerSlot) * sizeof(uint64_t);
    rbDesc.Height           = 1u;
    rbDesc.DepthOrArraySize = 1u;
    rbDesc.MipLevels        = 1u;
    rbDesc.SampleDesc.Count = 1u;
    rbDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(mDevice->CreateCommittedResource(
            &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)))) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    mGpuTimestampFreq  = freq;
    mTimestampHeap     = std::move(heap);
    mTimestampReadback = std::move(rbBuf);
    return true;
}

bool D3D12Runtime::EnsureCaptureResources(
    const D3D12_RESOURCE_DESC& bbDesc,
    ID3D12Resource*            c0Res,
    ID3D12Resource*            c5Res,
    bool                       needHdr
) noexcept {
    if (mDevice == nullptr || mCommandQueue == nullptr) {
        return false;
    }

    if (!mCaptureAllocator) {
        if (FAILED(mDevice->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mCaptureAllocator)))) {
            return false;
        }
    }
    if (!mCaptureCmdList) {
        if (FAILED(mDevice->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_DIRECT, mCaptureAllocator.Get(),
                nullptr, IID_PPV_ARGS(&mCaptureCmdList)))) {
            return false;
        }
        mCaptureCmdList->Close();
    }
    if (!mCaptureFence) {
        if (FAILED(mDevice->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mCaptureFence)))) {
            return false;
        }
        mCaptureFenceVal = 0ull;
    }
    if (mCaptureFenceEvent == nullptr) {
        mCaptureFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (mCaptureFenceEvent == nullptr) {
            return false;
        }
    }

    auto makeReadback = [&](
        ID3D12Resource*                         srcRes,
        const D3D12_RESOURCE_DESC&              srcDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT&     outFootprint,
        uint64_t&                               outBytes
    ) noexcept -> bool {
        (void)srcRes;
        UINT64 totalBytes = 0ull;
        mDevice->GetCopyableFootprints(&srcDesc, 0u, 1u, 0ull, &outFootprint, nullptr, nullptr, &totalBytes);
        if (totalBytes == 0ull) {
            return false;
        }
        if (outBuf && outBytes >= totalBytes) {
            return true;
        }
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width            = totalBytes;
        rbDesc.Height           = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels        = 1u;
        rbDesc.SampleDesc.Count = 1u;
        rbDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(mDevice->CreateCommittedResource(
                &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(outBuf.ReleaseAndGetAddressOf())))) {
            outBytes = 0ull;
            return false;
        }
        outBytes = totalBytes;
        return true;
    };

    if (!needHdr) {
        return makeReadback(nullptr, bbDesc, mCaptureReadback, mCaptureFootprint, mCaptureReadbackBytes);
    }

    bool ok = true;
    if (c0Res != nullptr) {
        ok &= makeReadback(c0Res, c0Res->GetDesc(), mHdrReadbackC0, mHdrFootprintC0, mHdrBytesC0);
    }
    if (c5Res != nullptr) {
        ok &= makeReadback(c5Res, c5Res->GetDesc(), mHdrReadbackC5, mHdrFootprintC5, mHdrBytesC5);
    }
    return ok;
}

void D3D12Runtime::RecordHdrTapCopy(
    ID3D12GraphicsCommandList*                cmdList,
    ID3D12Resource*                           srcRes,
    D3D12_RESOURCE_STATES                     currentState,
    ID3D12Resource*                           readbackBuf,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint
) noexcept {
    if (cmdList == nullptr || srcRes == nullptr || readbackBuf == nullptr || footprint.Footprint.Width == 0u) {
        return;
    }
    D3D12_RESOURCE_BARRIER toCopy{};
    toCopy.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopy.Transition.pResource   = srcRes;
    toCopy.Transition.Subresource = 0u;
    toCopy.Transition.StateBefore = currentState;
    toCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        cmdList->ResourceBarrier(1u, &toCopy);
    }

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource        = srcRes;
    srcLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0u;

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource       = readbackBuf;
    dstLoc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = footprint;

    cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);

    if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
        cmdList->ResourceBarrier(1u, &toCopy);
    }
}

void D3D12Runtime::PollControlFiles() noexcept {
    static const char* kCaptureTrigger =
        GetTempCaptureTriggerPath();
    static const char* kBenchTrigger =
        GetTempBenchTriggerPath();

    // Prefer benchmark or capture one at a time so captures never skew perf CSVs.
    {
        std::ifstream fin(kCaptureTrigger);
        if (fin.is_open()) {
            std::string line;
            std::getline(fin, line);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            const size_t p1 = line.find('|');
            if (p1 != std::string::npos) {
                const size_t p2       = line.find('|', p1 + 1u);
                std::string  outDir   = line.substr(0u, p1);
                std::string  cntStr   = (p2 != std::string::npos) ? line.substr(p1 + 1u, p2 - p1 - 1u) : line.substr(p1 + 1u);
                std::string  hdrStr   = (p2 != std::string::npos) ? line.substr(p2 + 1u) : "0";
                const uint32_t frames = static_cast<uint32_t>(std::max(2, std::atoi(cntStr.c_str())));
                const bool     hdr    = (std::atoi(hdrStr.c_str()) != 0);

                std::error_code ec;
                std::filesystem::create_directories(outDir, ec);
                if (hdr) {
                    std::filesystem::create_directories(outDir + "\\hdr", ec);
                }

                std::lock_guard<std::mutex> lock(mMutex);
                mCaptureOutDir       = std::move(outDir);
                mCaptureTargetFrames = frames;
                mCaptureWrittenCount = 0u;
                mCaptureDumpHdr      = hdr;
                mHdrCopiedThisFrame  = false;
                mCaptureActive       = true;
                return;
            }
        }
    }

    {
        std::ifstream fin(kBenchTrigger);
        if (fin.is_open()) {
            std::string line;
            std::getline(fin, line);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            const size_t p1 = line.find('|');
            if (p1 != std::string::npos) {
                std::string    csvPath = line.substr(0u, p1);
                const uint32_t frames  = static_cast<uint32_t>(std::max(30, std::atoi(line.substr(p1 + 1u).c_str())));
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(csvPath).parent_path(), ec);

                std::lock_guard<std::mutex> lock(mMutex);
                mBenchCsvPath      = std::move(csvPath);
                mBenchTargetFrames = frames;
                mBenchRows.clear();
                mBenchRows.reserve(frames);
                mBenchActive = true;
            }
        }
    }
}

void D3D12Runtime::CaptureFrameBeforePresent() noexcept {
    if (mDevice == nullptr || mCommandQueue == nullptr || mSwapChain == nullptr || mSwapchainBackbuffers.empty()) {
        return;
    }
    const UINT bbIdx = mSwapChain->GetCurrentBackBufferIndex();
    if (bbIdx >= mSwapchainBackbuffers.size()) {
        return;
    }
    ID3D12Resource* bb = mSwapchainBackbuffers[bbIdx];
    if (bb == nullptr) {
        return;
    }

    const D3D12_RESOURCE_DESC bbDesc = bb->GetDesc();
    ScopedInternalGuard       guard;
    if (!EnsureCaptureResources(bbDesc, nullptr, nullptr, false)) {
        return;
    }

    if (FAILED(mCaptureAllocator->Reset()) || FAILED(mCaptureCmdList->Reset(mCaptureAllocator.Get(), nullptr))) {
        return;
    }

    D3D12_RESOURCE_BARRIER toCopy{};
    toCopy.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopy.Transition.pResource   = bb;
    toCopy.Transition.Subresource = 0u;
    toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    toCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    mCaptureCmdList->ResourceBarrier(1u, &toCopy);

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource        = bb;
    srcLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0u;

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource       = mCaptureReadback.Get();
    dstLoc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = mCaptureFootprint;

    mCaptureCmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);

    toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
    mCaptureCmdList->ResourceBarrier(1u, &toCopy);
    if (FAILED(mCaptureCmdList->Close())) {
        return;
    }

    ID3D12CommandList* lists[1] = { mCaptureCmdList.Get() };
    mCommandQueue->ExecuteCommandLists(1u, lists);
    const UINT64 fenceTarget = ++mCaptureFenceVal;
    if (FAILED(mCommandQueue->Signal(mCaptureFence.Get(), fenceTarget))) {
        return;
    }
    if (mCaptureFence->GetCompletedValue() < fenceTarget) {
        mCaptureFence->SetEventOnCompletion(fenceTarget, mCaptureFenceEvent);
        WaitForSingleObject(mCaptureFenceEvent, 2000u);
    }

    const uint32_t w         = mCaptureFootprint.Footprint.Width;
    const uint32_t h         = mCaptureFootprint.Footprint.Height;
    const uint32_t srcPitch  = mCaptureFootprint.Footprint.RowPitch;
    const bool     isBgra    = (bbDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                bbDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    const bool     is10Bit   = (bbDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);

    const D3D12_RANGE rbRange{ 0u, static_cast<SIZE_T>(mCaptureReadbackBytes) };
    const D3D12_RANGE emptyWrite{ 0u, 0u };
    uint8_t*          mapped = nullptr;
    if (SUCCEEDED(mCaptureReadback->Map(0u, &rbRange, reinterpret_cast<void**>(&mapped))) && mapped != nullptr) {
        const uint32_t bmpStride  = (w * 3u + 3u) & ~3u;
        const uint32_t pixBytes   = bmpStride * h;
        const uint32_t fileBytes  = 54u + pixBytes;
        std::vector<uint8_t> bmp(fileBytes, 0u);

        bmp[0] = 'B';
        bmp[1] = 'M';
        std::memcpy(&bmp[2], &fileBytes, 4u);
        const uint32_t offBits = 54u;
        std::memcpy(&bmp[10], &offBits, 4u);
        const uint32_t hdrSize = 40u;
        std::memcpy(&bmp[14], &hdrSize, 4u);
        const int32_t bw = static_cast<int32_t>(w);
        const int32_t bh = static_cast<int32_t>(h);
        std::memcpy(&bmp[18], &bw, 4u);
        std::memcpy(&bmp[22], &bh, 4u);
        const uint16_t planes = 1u;
        const uint16_t bpp    = 24u;
        std::memcpy(&bmp[26], &planes, 2u);
        std::memcpy(&bmp[28], &bpp, 2u);
        std::memcpy(&bmp[34], &pixBytes, 4u);

        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t* srcRow = mapped + static_cast<size_t>(y) * srcPitch;
            uint8_t*       dstRow = bmp.data() + 54u + static_cast<size_t>(h - 1u - y) * bmpStride;
            if (is10Bit) {
                const uint32_t* p32 = reinterpret_cast<const uint32_t*>(srcRow);
                for (uint32_t x = 0u; x < w; ++x) {
                    const uint32_t v = p32[x];
                    dstRow[x * 3u + 2u] = static_cast<uint8_t>((v & 0x3FFu) >> 2u);
                    dstRow[x * 3u + 1u] = static_cast<uint8_t>(((v >> 10u) & 0x3FFu) >> 2u);
                    dstRow[x * 3u + 0u] = static_cast<uint8_t>(((v >> 20u) & 0x3FFu) >> 2u);
                }
            } else if (isBgra) {
                for (uint32_t x = 0u; x < w; ++x) {
                    dstRow[x * 3u + 0u] = srcRow[x * 4u + 0u];
                    dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
                    dstRow[x * 3u + 2u] = srcRow[x * 4u + 2u];
                }
            } else {
                for (uint32_t x = 0u; x < w; ++x) {
                    dstRow[x * 3u + 0u] = srcRow[x * 4u + 2u];
                    dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
                    dstRow[x * 3u + 2u] = srcRow[x * 4u + 0u];
                }
            }
        }
        mCaptureReadback->Unmap(0u, &emptyWrite);

        char fname[64]{};
        std::snprintf(fname, sizeof(fname), "\\frame_%04u.bmp", mCaptureWrittenCount);
        std::ofstream fout(mCaptureOutDir + fname, std::ios::binary | std::ios::trunc);
        if (fout.is_open()) {
            fout.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
        }
    }

    if (mHdrCopiedThisFrame) {
        auto writeHdrFile = [&](
            ID3D12Resource*                           rb,
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
            uint64_t                                  bytes,
            const char*                               prefix
        ) noexcept {
            if (rb == nullptr || bytes == 0u || fp.Footprint.Width == 0u) {
                return;
            }
            const D3D12_RANGE hdrRange{ 0u, static_cast<SIZE_T>(bytes) };
            uint8_t*          ptr = nullptr;
            if (SUCCEEDED(rb->Map(0u, &hdrRange, reinterpret_cast<void**>(&ptr))) && ptr != nullptr) {
                const uint32_t tightRow = fp.Footprint.Width * 8u; // RGBA16F
                char           hdrName[96]{};
                std::snprintf(hdrName, sizeof(hdrName), "\\hdr\\%s_%04u.f16", prefix, mCaptureWrittenCount);
                std::ofstream hout(mCaptureOutDir + hdrName, std::ios::binary | std::ios::trunc);
                if (hout.is_open()) {
                    for (uint32_t row = 0u; row < fp.Footprint.Height; ++row) {
                        hout.write(
                            reinterpret_cast<const char*>(ptr + static_cast<size_t>(row) * fp.Footprint.RowPitch),
                            static_cast<std::streamsize>(tightRow)
                        );
                    }
                }
                rb->Unmap(0u, &emptyWrite);
            }
        };
        writeHdrFile(mHdrReadbackC0.Get(), mHdrFootprintC0, mHdrBytesC0, "colortex0");
        writeHdrFile(mHdrReadbackC5.Get(), mHdrFootprintC5, mHdrBytesC5, "colortex5");
        mHdrCopiedThisFrame = false;
    }

    ++mCaptureWrittenCount;
    if (mCaptureWrittenCount >= mCaptureTargetFrames) {
        std::error_code ec;
        std::filesystem::remove(
            GetTempCaptureTriggerPath(), ec
        );
        std::ofstream df(mCaptureOutDir + "\\capture.done", std::ios::trunc);
        if (df.is_open()) {
            df << "frames=" << mCaptureWrittenCount << "\n";
        }
        mCaptureActive = false;
    }
}

HRESULT WINAPI D3D12Runtime::HookD3D12CreateDevice(
    IUnknown*         pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    REFIID            riid,
    void**            ppDevice
) {
    auto& hook = Instance();
#if defined(VIBRANTPT_STANDALONE) || defined(VIBRANTPT_DRED)
    {
        static bool sDredArmed = false;
        if (!sDredArmed) {
            Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings))) && dredSettings) {
                dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                sDredArmed = true;
            }
        }
    }
#endif
    const HRESULT hr = hook.mOrigD3D12CreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice != nullptr && *ppDevice != nullptr && g_InternalCallDepth == 0) {
        if (pAdapter != nullptr) {
            Microsoft::WRL::ComPtr<IDXGIObject> dxgiObj;
            if (SUCCEEDED(pAdapter->QueryInterface(IID_PPV_ARGS(&dxgiObj)))) {
                Microsoft::WRL::ComPtr<IDXGIFactory2> fac2;
                if (SUCCEEDED(dxgiObj->GetParent(IID_PPV_ARGS(&fac2)))) {
                    hook.LazyHookFactory(fac2.Get());
                }
            }
        }
        if (riid == __uuidof(ID3D12Device)) {
            hook.LazyHookDevice(static_cast<ID3D12Device*>(*ppDevice));
        } else {
            Microsoft::WRL::ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&dev)))) {
                hook.LazyHookDevice(dev.Get());
            }
        }
    }
    return hr;
}

HRESULT WINAPI D3D12Runtime::HookCreateDXGIFactory1(REFIID riid, void** ppFactory) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory != nullptr && *ppFactory != nullptr && g_InternalCallDepth == 0) {
        hook.LazyHookFactory(static_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

HRESULT WINAPI D3D12Runtime::HookCreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreateDXGIFactory2(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory != nullptr && *ppFactory != nullptr && g_InternalCallDepth == 0) {
        hook.LazyHookFactory(static_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateSwapChain(
    IDXGIFactory*         self,
    IUnknown*             pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain**      ppSwapChain
) {
    auto& hook = Instance();
    if (pDevice != nullptr && hook.mCommandQueue == nullptr && g_InternalCallDepth == 0) {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> cq;
        if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&cq))) &&
            cq->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                hook.mCommandQueue = cq.Get();
            }
            hook.LazyHookCommandQueue(cq.Get());
        }
    }
    const HRESULT hr = hook.mOrigCreateSwapChain(self, pDevice, pDesc, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain != nullptr && *ppSwapChain != nullptr && g_InternalCallDepth == 0) {
        hook.LazyHookSwapChain(*ppSwapChain);
    }
    return hr;
}

namespace {
std::atomic<bool> g_SwapChainAllowTearingApplied{ false };
std::atomic<uint32_t> g_AppliedMaxFrameLatency{ 0u };
bool QueryFactoryAllowTearing(IDXGIFactory2* fac2) noexcept {
    if (fac2 == nullptr) return false;
    Microsoft::WRL::ComPtr<IDXGIFactory5> fac5;
    BOOL sup = FALSE;
    if (SUCCEEDED(fac2->QueryInterface(IID_PPV_ARGS(&fac5))) && fac5) {
        if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &sup, sizeof(sup)))) {
            return sup != FALSE;
        }
    }
    return false;
}
} // namespace

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateSwapChainForHwnd(
    IDXGIFactory2*                         self,
    IUnknown*                              pDevice,
    HWND                                   hWnd,
    const DXGI_SWAP_CHAIN_DESC1*           pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput*                           pRestrictToOutput,
    IDXGISwapChain1**                      ppSwapChain
) {
    auto& hook = Instance();
    if (pDevice != nullptr && hook.mCommandQueue == nullptr && g_InternalCallDepth == 0) {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> cq;
        if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&cq))) &&
            cq->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                hook.mCommandQueue = cq.Get();
            }
            hook.LazyHookCommandQueue(cq.Get());
        }
    }
    const bool tearSup = (g_InternalCallDepth == 0) ? QueryFactoryAllowTearing(self) : false;
    const bool isFlip  = (pDesc != nullptr) && (pDesc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || pDesc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    const bool wantTear = tearSup && isFlip && (pFullscreenDesc == nullptr || pFullscreenDesc->Windowed != FALSE);
    DXGI_SWAP_CHAIN_DESC1 modDesc{};
    HRESULT hr = E_FAIL;
    bool appliedTear = false;
    if (wantTear) {
        modDesc = *pDesc;
        modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        hr = hook.mOrigCreateSwapChainForHwnd(self, pDevice, hWnd, &modDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
        appliedTear = SUCCEEDED(hr);
    }
    if (!appliedTear) {
        hr = hook.mOrigCreateSwapChainForHwnd(self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
    }
    if (SUCCEEDED(hr) && g_InternalCallDepth == 0 && pDesc != nullptr) {
        g_SwapChainAllowTearingApplied.store(appliedTear || ((pDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u), std::memory_order_release);
        char sbuf[192]{};
        std::snprintf(sbuf, sizeof(sbuf), "[SWAPCHAIN_DESC] kind=Hwnd buf=%u fmt=%u effect=%u origFlags=0x%X tearingSup=%d tearingApplied=%d",
            pDesc->BufferCount, static_cast<unsigned>(pDesc->Format), static_cast<unsigned>(pDesc->SwapEffect), pDesc->Flags, tearSup ? 1 : 0, appliedTear ? 1 : 0);
        D3D12Runtime::LogInfoLine(sbuf);
    }
    if (SUCCEEDED(hr) && ppSwapChain != nullptr && *ppSwapChain != nullptr && g_InternalCallDepth == 0) {
        hook.LazyHookSwapChain(*ppSwapChain);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateSwapChainForCoreWindow(
    IDXGIFactory2*               self,
    IUnknown*                    pDevice,
    IUnknown*                    pWindow,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    IDXGIOutput*                 pRestrictToOutput,
    IDXGISwapChain1**            ppSwapChain
) {
    auto& hook = Instance();
    if (pDevice != nullptr && hook.mCommandQueue == nullptr && g_InternalCallDepth == 0) {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> cq;
        if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&cq))) &&
            cq->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                hook.mCommandQueue = cq.Get();
            }
            hook.LazyHookCommandQueue(cq.Get());
        }
    }
    const bool tearSup = (g_InternalCallDepth == 0) ? QueryFactoryAllowTearing(self) : false;
    const bool isFlip  = (pDesc != nullptr) && (pDesc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || pDesc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    const bool wantTear = tearSup && isFlip;
    DXGI_SWAP_CHAIN_DESC1 modDesc{};
    HRESULT hr = E_FAIL;
    bool appliedTear = false;
    if (wantTear) {
        modDesc = *pDesc;
        modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        hr = hook.mOrigCreateSwapChainForCoreWnd(self, pDevice, pWindow, &modDesc, pRestrictToOutput, ppSwapChain);
        appliedTear = SUCCEEDED(hr);
    }
    if (!appliedTear) {
        hr = hook.mOrigCreateSwapChainForCoreWnd(self, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
    }
    if (SUCCEEDED(hr) && g_InternalCallDepth == 0 && pDesc != nullptr) {
        g_SwapChainAllowTearingApplied.store(appliedTear || ((pDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u), std::memory_order_release);
        char sbuf[192]{};
        std::snprintf(sbuf, sizeof(sbuf), "[SWAPCHAIN_DESC] kind=CoreWnd buf=%u fmt=%u effect=%u origFlags=0x%X tearingSup=%d tearingApplied=%d",
            pDesc->BufferCount, static_cast<unsigned>(pDesc->Format), static_cast<unsigned>(pDesc->SwapEffect), pDesc->Flags, tearSup ? 1 : 0, appliedTear ? 1 : 0);
        D3D12Runtime::LogInfoLine(sbuf);
    }
    if (SUCCEEDED(hr) && ppSwapChain != nullptr && *ppSwapChain != nullptr && g_InternalCallDepth == 0) {
        hook.LazyHookSwapChain(*ppSwapChain);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateCommandList(
    ID3D12Device*           self,
    UINT                    nodeMask,
    D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* pCommandAllocator,
    ID3D12PipelineState*    pInitialState,
    REFIID                  riid,
    void**                  ppCommandList
) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreateCommandList(
        self, nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList
    );
    if (SUCCEEDED(hr) && type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        ppCommandList != nullptr && *ppCommandList != nullptr && g_InternalCallDepth == 0) {
        if (riid == __uuidof(ID3D12GraphicsCommandList)) {
            hook.LazyHookCommandList(static_cast<ID3D12GraphicsCommandList*>(*ppCommandList));
        } else {
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
            if (SUCCEEDED(static_cast<IUnknown*>(*ppCommandList)->QueryInterface(IID_PPV_ARGS(&cl)))) {
                hook.LazyHookCommandList(cl.Get());
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateCommittedResource(
    ID3D12Device*                self,
    const D3D12_HEAP_PROPERTIES* pHeapProperties,
    D3D12_HEAP_FLAGS             HeapFlags,
    const D3D12_RESOURCE_DESC*   pDesc,
    D3D12_RESOURCE_STATES        InitialResourceState,
    const D3D12_CLEAR_VALUE*     pOptimizedClearValue,
    REFIID                       riidResource,
    void**                       ppvResource
) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0) {
        return hook.mOrigCreateCommittedResource(
            self, pHeapProperties, HeapFlags, pDesc,
            InitialResourceState, pOptimizedClearValue, riidResource, ppvResource
        );
    }

    D3D12_RESOURCE_DESC        modifiedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    bool                       triedAddUav   = false;
    bool                       promotedDepth = false;
    DXGI_FORMAT                origDepthFmt  = DXGI_FORMAT_UNKNOWN;

    RenderDragonDumper::Instance().InitializeOnce();
    RenderDragonFrontend::Instance().InitializeOnce();
    const bool isRdPrimary = RenderDragonFrontend::Instance().IsRenderDragonPrimary();
    // Promote scene-sized typed depth textures (D24S8 / D32F / D32S8, 1x or MSAA, DEFAULT or CUSTOM heap)
    // to SRV-able typeless formats so Simple/Fancy BedrockLOD and Phase 5 composite can sample Mojang's depth cleanly.
    if (pHeapProperties != nullptr &&
        (pHeapProperties->Type == D3D12_HEAP_TYPE_DEFAULT || pHeapProperties->Type == D3D12_HEAP_TYPE_CUSTOM) &&
        pDesc != nullptr &&
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        pDesc->Width >= 640ull && pDesc->Height >= 360u &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        DXGI_FORMAT typeless = pDesc->Format;
        if (pDesc->Format == DXGI_FORMAT_D24_UNORM_S8_UINT)          typeless = DXGI_FORMAT_R24G8_TYPELESS;
        else if (pDesc->Format == DXGI_FORMAT_D32_FLOAT)             typeless = DXGI_FORMAT_R32_TYPELESS;
        else if (pDesc->Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)  typeless = DXGI_FORMAT_R32G8X24_TYPELESS;
        const bool isSceneDepth =
            typeless == DXGI_FORMAT_R24G8_TYPELESS ||
            typeless == DXGI_FORMAT_R32_TYPELESS ||
            typeless == DXGI_FORMAT_R32G8X24_TYPELESS;
        const bool denySrv = ((pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0);
        if (isSceneDepth && (denySrv || typeless != pDesc->Format)) {
            modifiedDesc        = *pDesc;
            modifiedDesc.Format = typeless;
            modifiedDesc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
            effectiveDesc       = &modifiedDesc;
            promotedDepth       = true;
            origDepthFmt        = pDesc->Format;
        }
    }
    if (!promotedDepth && !isRdPrimary && !RenderDragonDumper::Instance().IsLegacyHookBypassed() &&
        pHeapProperties != nullptr && pHeapProperties->Type == D3D12_HEAP_TYPE_DEFAULT &&
        pDesc != nullptr &&
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        pDesc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        pDesc->SampleDesc.Count == 1u &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        // Ensure colortex0 and colortex5 allow UAV access for RayQuery & DLSS-RR (legacy path only).
        modifiedDesc = *pDesc;
        modifiedDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        effectiveDesc = &modifiedDesc;
        triedAddUav   = true;
    }

    // Detect legacy shaderpack reload burst without mutating mStateTracker/mStreamline off the render thread.
    const bool isHdrRgba16fCreate =
        triedAddUav &&
        !isRdPrimary &&
        g_InternalCallDepth == 0 &&
        InitialResourceState == D3D12_RESOURCE_STATE_RENDER_TARGET &&
        effectiveDesc->Width >= 640ull &&
        effectiveDesc->Height >= 360u &&
        effectiveDesc->Width != effectiveDesc->Height;

    if (isHdrRgba16fCreate) {
        bool needReload = false;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            const uint64_t curFrame = hook.mFrameIndex;
            if (g_HasHdrRgba16fBurst && curFrame > g_LastHdrRgba16fBurstFrame + 2ull) {
                hook.mFrameRes.colortex0         = nullptr;
                hook.mFrameRes.colortex1         = nullptr;
                hook.mFrameRes.colortex2         = nullptr;
                hook.mFrameRes.colortex3         = nullptr;
                hook.mFrameRes.colortex4         = nullptr;
                hook.mFrameRes.colortex5         = nullptr;
                hook.mFrameRes.colortex6         = nullptr;
                hook.mFrameRes.colortex7         = nullptr;
                hook.mFrameRes.depthtex0         = nullptr;
                hook.mOpaqueDepthCopiedThisFrame = false;
                hook.mFrameRes.renderWidth       = 0u;
                hook.mFrameRes.renderHeight      = 0u;
                hook.mHdrRgba16fTargets.clear();
                hook.mHdrRgba16fWidth            = 0ull;
                hook.mHdrRgba16fHeight           = 0u;
                hook.ClearAllCmdListShards();
                hook.mLastRgba16fToSrv           = nullptr;
                hook.mGbufferSeenThisFrame       = false;
                hook.mDlssEvaluatedThisFrame     = false;
                hook.mResetDlssHistory           = true;
                g_ReloadCooldownFrames           = 12u;
                needReload                       = true;
            }
            g_HasHdrRgba16fBurst       = true;
            g_LastHdrRgba16fBurstFrame = curFrame;
        }
        if (needReload) {
            // Defer mStateTracker/mStreamline resource teardown to the render thread (never race off-thread!).
            hook.mPendingLegacyReload.store(true, std::memory_order_release);
            D3D12Runtime::LogCalibrationLine("[RELOAD_RESET] legacy RGBA16F burst detected; deferred render-thread resource reset");
        }
    }

    HRESULT hr = hook.mOrigCreateCommittedResource(
        self, pHeapProperties, HeapFlags, effectiveDesc,
        InitialResourceState, pOptimizedClearValue, riidResource, ppvResource
    );

    if (FAILED(hr) && (triedAddUav || promotedDepth)) {
        effectiveDesc = pDesc;
        promotedDepth = false;
        hr = hook.mOrigCreateCommittedResource(
            self, pHeapProperties, HeapFlags, pDesc,
            InitialResourceState, pOptimizedClearValue, riidResource, ppvResource
        );
    }

    if (SUCCEEDED(hr) && ppvResource != nullptr && *ppvResource != nullptr && effectiveDesc != nullptr) {
        ID3D12Resource* createdRes = nullptr;
        if (riidResource == __uuidof(ID3D12Resource)) {
            createdRes = static_cast<ID3D12Resource*>(*ppvResource);
        }

        if (createdRes != nullptr) {
            if (promotedDepth && origDepthFmt != effectiveDesc->Format) {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                g_PromotedDepthOrigFmt[createdRes] = origDepthFmt;
            }
            const bool isTex2D = (effectiveDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
            const bool isRtOrDs = ((effectiveDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0);
            bool shouldLogTex = false;
            {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                if (!isRdPrimary && isTex2D && effectiveDesc->Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                    (effectiveDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
                    InitialResourceState == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                    effectiveDesc->Width >= 640ull && effectiveDesc->Height >= 360u &&
                    effectiveDesc->Width != effectiveDesc->Height) {
                    if (!hook.mHdrRgba16fTargets.empty() &&
                        (hook.mHdrRgba16fWidth != effectiveDesc->Width || hook.mHdrRgba16fHeight != effectiveDesc->Height)) {
                        hook.mHdrRgba16fTargets.clear();
                    }
                    if (std::find(hook.mHdrRgba16fTargets.begin(), hook.mHdrRgba16fTargets.end(), createdRes) ==
                        hook.mHdrRgba16fTargets.end()) {
                        if (hook.mHdrRgba16fTargets.size() >= 16u) {
                            hook.mHdrRgba16fTargets.erase(hook.mHdrRgba16fTargets.begin());
                        }
                        hook.mHdrRgba16fTargets.push_back(createdRes);
                        hook.mHdrRgba16fWidth  = effectiveDesc->Width;
                        hook.mHdrRgba16fHeight = effectiveDesc->Height;
                    }
                }
                hook.ClassifyAndTrackResource(createdRes, *effectiveDesc, InitialResourceState);
                RenderDragonDumper::Instance().TrackTexture2D(createdRes, *effectiveDesc, InitialResourceState);
                if (isTex2D && g_InternalCallDepth == 0) {
                    terrain::TerrainAtlasCapture::Instance().OnCreateCommittedResource(createdRes, *effectiveDesc);
                }
                if (isTex2D && isRtOrDs) {
                    hook.mTrackedResourceStates[createdRes] = InitialResourceState;
                    if (!hook.mCameraUpdated && hook.mCalibTextureCount < 96u) {
                        ++hook.mCalibTextureCount;
                        shouldLogTex = true;
                    }
                }
            }
            if (shouldLogTex) {
                char buf[288]{};
                std::snprintf(
                    buf, sizeof(buf),
                    "[TEX] res=%p %llux%u fmt=%u flags=0x%X initState=0x%X heap=%u msaa=%u addUav=%d hr=0x%08lX",
                    static_cast<void*>(createdRes),
                    static_cast<unsigned long long>(effectiveDesc->Width),
                    effectiveDesc->Height,
                    static_cast<unsigned>(effectiveDesc->Format),
                    static_cast<unsigned>(effectiveDesc->Flags),
                    static_cast<unsigned>(InitialResourceState),
                    pHeapProperties ? static_cast<unsigned>(pHeapProperties->Type) : 99u,
                    effectiveDesc->SampleDesc.Count,
                    triedAddUav ? 1 : 0,
                    static_cast<unsigned long>(hr)
                );
                WriteCalibrationLine(buf);
            }
        }
    }
    return hr;
}

void STDMETHODCALLTYPE D3D12Runtime::HookCreateShaderResourceView(
    ID3D12Device*                          self,
    ID3D12Resource*                        pResource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE            DestDescriptor
) {
    auto& hook = Instance();
    hook.mOrigCreateShaderResourceView(self, pResource, pDesc, DestDescriptor);
    if (g_InternalCallDepth == 0 && pResource != nullptr) {
        terrain::TerrainAtlasCapture::Instance().OnCreateShaderResourceView(self, pResource, pDesc, DestDescriptor);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookCopyTextureRegion(
    ID3D12GraphicsCommandList*         self,
    const D3D12_TEXTURE_COPY_LOCATION* pDst,
    UINT                               DstX,
    UINT                               DstY,
    UINT                               DstZ,
    const D3D12_TEXTURE_COPY_LOCATION* pSrc,
    const D3D12_BOX*                   pSrcBox
) {
    auto& hook = Instance();
    hook.mOrigCopyTextureRegion(self, pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
    if (g_InternalCallDepth == 0 && pDst != nullptr) {
        terrain::TerrainAtlasCapture::Instance().OnCopyTextureRegion(self, pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookCreateRenderTargetView(
    ID3D12Device*                        self,
    ID3D12Resource*                      pResource,
    const D3D12_RENDER_TARGET_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE          DestDescriptor
) {
    auto& hook = Instance();
    hook.mOrigCreateRenderTargetView(self, pResource, pDesc, DestDescriptor);

    if (g_InternalCallDepth == 0 && pResource != nullptr) {
        RenderDragonDumper::Instance().TrackRTV(DestDescriptor, pResource, pDesc ? pDesc->Format : DXGI_FORMAT_UNKNOWN);
        std::lock_guard<std::mutex> lock(hook.mMutex);
        hook.RegisterRTV(DestDescriptor, pResource);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookCreateDepthStencilView(
    ID3D12Device*                         self,
    ID3D12Resource*                       pResource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC*  pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE           DestDescriptor
) {
    auto& hook = Instance();
    D3D12_DEPTH_STENCIL_VIEW_DESC fallbackDesc{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* useDesc = pDesc;
    if (g_InternalCallDepth == 0 && pResource != nullptr && pDesc == nullptr) {
        std::lock_guard<std::mutex> lock(hook.mMutex);
        if (auto it = g_PromotedDepthOrigFmt.find(pResource); it != g_PromotedDepthOrigFmt.end()) {
            fallbackDesc.Format        = it->second;
            fallbackDesc.ViewDimension = (pResource->GetDesc().SampleDesc.Count > 1u)
                ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                : D3D12_DSV_DIMENSION_TEXTURE2D;
            useDesc = &fallbackDesc;
        }
    }
    hook.mOrigCreateDepthStencilView(self, pResource, useDesc, DestDescriptor);

    if (g_InternalCallDepth == 0 && pResource != nullptr) {
        RenderDragonDumper::Instance().TrackDSV(DestDescriptor, pResource, useDesc ? useDesc->Format : DXGI_FORMAT_UNKNOWN);
        std::lock_guard<std::mutex> lock(hook.mMutex);
        hook.RegisterDSV(DestDescriptor, pResource);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookResourceBarrier(
    ID3D12GraphicsCommandList*    self,
    UINT                          NumBarriers,
    const D3D12_RESOURCE_BARRIER* pBarriers
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && RenderDragonDumper::Instance().IsRecording()) {
        RenderDragonDumper::Instance().RecordResourceBarrier(self, NumBarriers, pBarriers);
    }
    if (g_InternalCallDepth == 0 && pBarriers != nullptr && NumBarriers > 0u) {
        if (RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            auto& rd = RenderDragonFrontend::Instance();
            for (UINT i = 0; i < NumBarriers; ++i) {
                if (pBarriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                    pBarriers[i].Transition.pResource != nullptr) {
                    rd.OnResourceBarrier(
                        self,
                        pBarriers[i].Transition.pResource,
                        pBarriers[i].Transition.StateBefore,
                        pBarriers[i].Transition.StateAfter
                    );
                }
            }
        }
        if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
        std::lock_guard<std::mutex> lock(hook.mMutex);
        for (UINT i = 0; i < NumBarriers; ++i) {
            if (pBarriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                continue;
            }
            const auto& tr = pBarriers[i].Transition;
            if (tr.pResource == nullptr) {
                continue;
            }
            auto it = hook.mTrackedResourceStates.find(tr.pResource);
            if (it != hook.mTrackedResourceStates.end()) {
                if (tr.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || tr.Subresource == 0u) {
                    it->second = tr.StateAfter;
                }
                const D3D12_RESOURCE_STATES srvMask =
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (tr.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                    (tr.StateAfter & srvMask) != 0 &&
                    tr.pResource != hook.mFrameRes.colortex3 &&
                    std::find(hook.mHdrRgba16fTargets.begin(), hook.mHdrRgba16fTargets.end(), tr.pResource) !=
                        hook.mHdrRgba16fTargets.end()) {
                    hook.mLastRgba16fToSrv = tr.pResource;
                }
                if (hook.mCalibCapturing && hook.mCalibLinesInFrame < 600u) {
                    ++hook.mCalibLinesInFrame;
                    char buf[192]{};
                    std::snprintf(
                        buf, sizeof(buf),
                        "[BARRIER] cmd=%p res=%p sub=%u 0x%X->0x%X",
                        static_cast<void*>(self),
                        static_cast<void*>(tr.pResource),
                        tr.Subresource,
                        static_cast<unsigned>(tr.StateBefore),
                        static_cast<unsigned>(tr.StateAfter)
                    );
                    WriteCalibrationLine(buf);
                }
            }
        }
        }
    }
    if (hook.mOrigResourceBarrier != nullptr) {
        hook.mOrigResourceBarrier(self, NumBarriers, pBarriers);
    }
    if (g_InternalCallDepth == 0 && RenderDragonDumper::Instance().IsRecording()) {
        ScopedInternalGuard guard;
        RenderDragonDumper::Instance().OnPostResourceBarrier(self, NumBarriers, pBarriers);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookOMSetStencilRef(
    ID3D12GraphicsCommandList* self,
    UINT                       StencilRef
) {
    auto& hook = Instance();
    bool suppressCall = false;
    if (g_InternalCallDepth == 0) {
        auto& st = hook.GetCmdListStateFast(self);
        st.origStencilRef = StencilRef;
        suppressCall = st.stencilRefOverridden;
    }
    if (!suppressCall && hook.mOrigOMSetStencilRef != nullptr) {
        hook.mOrigOMSetStencilRef(self, StencilRef);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookClearDepthStencilView(
    ID3D12GraphicsCommandList*  self,
    D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView,
    D3D12_CLEAR_FLAGS           ClearFlags,
    FLOAT                       Depth,
    UINT8                       Stencil,
    UINT                        NumRects,
    const D3D12_RECT*           pRects
) {
    auto& hook = Instance();
    if (hook.mOrigClearDepthStencilView != nullptr) {
        hook.mOrigClearDepthStencilView(self, DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
    }
    if (g_InternalCallDepth == 0 && (ClearFlags & D3D12_CLEAR_FLAG_DEPTH) != 0u) {
        ID3D12Resource* dsvRes = nullptr;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            auto it = hook.mDsvToResource.find(DepthStencilView.ptr);
            if (it != hook.mDsvToResource.end()) {
                dsvRes = it->second;
            }
        }
        if (dsvRes != nullptr) {
            RenderDragonFrontend::Instance().OnClearDepthStencilView(self, dsvRes);
        }
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookSetPipelineState(
    ID3D12GraphicsCommandList* self,
    ID3D12PipelineState*       pPipelineState
) {
    const bool profHook = (g_InternalCallDepth == 0) && (core::FrameTelemetry::Instance().IsBenchCapturing() || overlay::ImGuiOverlay::Instance().IsVisible());
    LARGE_INTEGER hp0{}, hp1{};
    if (profHook) QueryPerformanceCounter(&hp0);
    if (g_InternalCallDepth == 0) { RenderDragonFrontend::Instance().OnSetPipelineState(self, pPipelineState); }
    auto& hook = Instance();
    ID3D12PipelineState* effectivePso = pPipelineState;
    bool needsRefFF = false;
    bool doSetStencilRef = false;
    UINT stencilRefToApply = 0u;
    if (g_InternalCallDepth == 0) {
        if (RenderDragonDumper::Instance().IsRecording()) {
            RenderDragonDumper::Instance().RecordSetPipelineState(self, pPipelineState);
        }
        if (pPipelineState != nullptr) {
            if (ID3D12PipelineState* compPso = RenderDragonFrontend::Instance().ResolveCompanionPso(self, pPipelineState, &needsRefFF)) {
                effectivePso = compPso;
            }
        }
        {
            auto& st = hook.GetCmdListStateFast(self);
            st.pipelineState = pPipelineState;
            if (needsRefFF) {
                if (!st.stencilRefOverridden) {
                    st.stencilRefOverridden = true;
                    doSetStencilRef         = true;
                    stencilRefToApply       = 0xFFu;
                }
            } else if (st.stencilRefOverridden) {
                st.stencilRefOverridden = false;
                doSetStencilRef         = true;
                stencilRefToApply       = st.origStencilRef;
            }
        }
    }
    if (profHook) {
        QueryPerformanceCounter(&hp1);
        core::FrameTelemetry::Instance().AddCpuHookQpcTicks(hp1.QuadPart - hp0.QuadPart);
    }
    hook.mOrigSetPipelineState(self, effectivePso);
    if (doSetStencilRef && hook.mOrigOMSetStencilRef != nullptr) {
        hook.mOrigOMSetStencilRef(self, stencilRefToApply);
    }
}

void STDMETHODCALLTYPE D3D12Runtime::HookExecuteCommandLists(
    ID3D12CommandQueue*       self,
    UINT                      NumCommandLists,
    ID3D12CommandList* const* ppCommandLists
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && RenderDragonDumper::Instance().IsRecording()) {
        RenderDragonDumper::Instance().OnExecuteCommandLists(self, NumCommandLists, ppCommandLists);
    }

    if (g_InternalCallDepth == 0 &&
        NumCommandLists >= 8u &&
        ppCommandLists != nullptr &&
        RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
        static const bool sRdSpliceDisabled = []() noexcept {
            char buf[16]{};
            const DWORD n = GetEnvironmentVariableA("VIBRANTPT_RD_SPLICE", buf, sizeof(buf));
            return (n > 0u && buf[0] == '0');
        }();
        static const bool sHookPassthroughEnv = []() noexcept {
            char buf[16]{};
            const DWORD n = GetEnvironmentVariableA("VIBRANTPT_HOOK_PASSTHROUGH", buf, sizeof(buf));
            return (n > 0u && buf[0] == '1');
        }();
        const bool bypassVv = sHookPassthroughEnv || core::SettingsStore::Instance().Snapshot().bypassToVibrantVisuals;
        core::g_BypassToVibrantVisuals.store(bypassVv, std::memory_order_relaxed);
        static bool sWasBypassed = false;
        if (sWasBypassed && !bypassVv) {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            hook.mResetDlssHistory = true; hook.mPendingResizeResetFrames = 4u; SetResizeResetFramesRemaining(4u);
            g_RdNeedsCamDrain.store(true, std::memory_order_release);
            if (hook.mStateTracker != nullptr) hook.mStateTracker->RequestVolumetricReset();
        }
        sWasBypassed = bypassVv;
        if (bypassVv && NumCommandLists >= 16u) RenderDragonFrontend::Instance().SetLastFrameSpliced(false, false, false, false);
        bool camReady = false;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            camReady = hook.mCameraUpdated;
        }
        // Phase 3: Sync CPU-side stage suppression flags with priority-5 BedrockInjector.dll (BedrockHostApiV3)
        {
            static const bool sNoHostSkipEnv = []() noexcept {
                char buf[16]{};
                const DWORD n = GetEnvironmentVariableA("VIBRANTPT_NO_HOST_SKIP", buf, sizeof(buf));
                return (n > 0u && buf[0] == '1');
            }();
            static const BedrockHostApiV3* sHostV3 = []() noexcept -> const BedrockHostApiV3* {
                if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
                    if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV3>(
                            ::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV3"))) {
                        const auto* api = fn(BEDROCK_HOST_API_ABI_V3);
                        if (api != nullptr && api->structSize >= sizeof(BedrockHostApiV3) && api->abiVersion == BEDROCK_HOST_API_ABI_V3) {
                            return api;
                        }
                    }
                }
                return nullptr;
            }();
            if (sHostV3 != nullptr && sHostV3->SetPassSkipFlags != nullptr) {
                const RenderDragonFrameTargets feSnap = RenderDragonFrontend::Instance().Targets();
                const bool vvGbufActive = feSnap.HasOpaqueGBuffer();
                const bool sfFeActive   = SimpleGBufferFrontend::Instance().IsEnabled();
                uint32_t desiredSkip = 0u;
                if (!sRdSpliceDisabled && !bypassVv && !sNoHostSkipEnv && camReady) {
                    if (vvGbufActive) {
                        desiredSkip = HOST_SKIP_SHADOW_CASCADES | HOST_SKIP_DEAD_VV_STAGES;
                        if (core::SettingsStore::Instance().StripVanillaVertexAO()) {
                            desiredSkip |= HOST_DISABLE_BAKED_VERTEX_AO;
                        }
                    } else if (sfFeActive && core::SettingsStore::Instance().StripVanillaVertexAO()) {
                        desiredSkip |= HOST_DISABLE_BAKED_VERTEX_AO;
                    }
                }
                // Preserve HOST_SKIP_NATIVE_TERRAIN if managed by SimpleGBufferFrontend (Phase 5)
                const uint32_t curSkip = (sHostV3->GetPassSkipFlags != nullptr) ? sHostV3->GetPassSkipFlags() : 0u;
                desiredSkip |= (curSkip & HOST_SKIP_NATIVE_TERRAIN);
                if (desiredSkip != curSkip) {
                    sHostV3->SetPassSkipFlags(desiredSkip);
                }
            }
        }
        if (!sRdSpliceDisabled && !bypassVv) {
            RenderDragonFrameTargets targets = RenderDragonFrontend::Instance().Targets();
            const bool hasGbuf   = targets.HasOpaqueGBuffer();
            const bool hasPreHud = (targets.preHudLdr != nullptr) && targets.preHudSeenThisFrame;
            int opaqueIdx  = -1;
            int transIdx   = -1;
            int fwdBegIdx  = -1;
            int fwdEndIdx  = -1;
            int preHudIdx  = -1;
            if (camReady && hasGbuf && hasPreHud &&
                targets.opaqueGbufDoneCmdList != nullptr &&
                targets.preHudDoneCmdList != nullptr) {
                SimpleGBufferFrontend::Instance().SetEnabled(false, false);
                auto& rdFeIdx = RenderDragonFrontend::Instance();
                for (UINT i = 0u; i < NumCommandLists; ++i) {
                    auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[i]);
                    if (rdFeIdx.IsGbufDoneCmdList(gcl)) {
                        if (opaqueIdx < 0) {
                            opaqueIdx = static_cast<int>(i);
                        } else {
                            transIdx = static_cast<int>(i);
                        }
                    }
                    if (targets.forwardBeginCmdList != nullptr && ppCommandLists[i] == targets.forwardBeginCmdList && fwdBegIdx < 0) {
                        fwdBegIdx = static_cast<int>(i);
                    }
                    if (targets.forwardEndCmdList != nullptr && ppCommandLists[i] == targets.forwardEndCmdList && fwdEndIdx < 0) {
                        fwdEndIdx = static_cast<int>(i);
                    }
                    if (ppCommandLists[i] == targets.preHudDoneCmdList && preHudIdx < 0) {
                        preHudIdx = static_cast<int>(i);
                    }
                }
                static const bool sRdTransDisabled = []() noexcept {
                    char b[16]{};
                    const DWORD n = GetEnvironmentVariableA("VIBRANTPT_RD_TRANSLUCENT", b, sizeof(b));
                    return (n > 0u && b[0] == '0');
                }();
                const bool hasTranslucentSplice =
                    !sRdTransDisabled && targets.translucentSeenThisFrame &&
                    (opaqueIdx >= 0) && (transIdx > opaqueIdx) && (transIdx < preHudIdx) &&
                    (targets.translucentDepth != nullptr) && (targets.opaqueDepth != nullptr) &&
                    (targets.translucentDepth != targets.opaqueDepth);
                if (hasTranslucentSplice) {
                    static bool sLoggedTrans = false;
                    if (!sLoggedTrans) {
                        sLoggedTrans = true;
                        char tb[192]{};
                        std::snprintf(tb, sizeof(tb),
                            "[RD_TRANS_SPLICE] Active! opaqueIdx=%d transIdx=%d preHudIdx=%d transDepth=%p",
                            opaqueIdx, transIdx, preHudIdx, static_cast<void*>(targets.translucentDepth));
                        WriteCalibrationLine(tb);
                    }
                }
                const char* resizeSkipReason = nullptr;
                if (opaqueIdx < 0 || preHudIdx <= opaqueIdx) {
                    resizeSkipReason = "idxOrder";
                } else if (targets.opaquePrepassDraws == 0u) {
                    resizeSkipReason = "noOpaqueDraws";
                }
                if (opaqueIdx >= 0 && preHudIdx > opaqueIdx && targets.opaquePrepassDraws > 0u) {
                    ScopedInternalGuard guard;
                    if (hook.mDevice != nullptr && hook.mDevice->GetDeviceRemovedReason() != S_OK) {
                        static std::atomic<bool> sLoggedDevRemoved{ false };
                        if (!sLoggedDevRemoved.exchange(true, std::memory_order_acq_rel)) {
                            char drb[128]{};
                            std::snprintf(drb, sizeof(drb), "[D3D12_DEVICE_REMOVED] reason=0x%08lX; bypassing splice safely",
                                          static_cast<unsigned long>(hook.mDevice->GetDeviceRemovedReason()));
                            WriteCalibrationLine(drb);
                        }
                        RenderDragonFrontend::Instance().SetLastFrameSpliced(false, false, false, false);
                        hook.mOrigExecuteCommandLists(self, NumCommandLists, ppCommandLists);
                        return;
                    }
                    hook.ProcessPendingWorldResetOnRenderThread();
                    const DXGI_FORMAT opqDepthFmt = (targets.opaqueDepth != nullptr)
                        ? targets.opaqueDepth->GetDesc().Format
                        : DXGI_FORMAT_R24G8_TYPELESS;
                    if (hook.EnsureRdSpliceResources(targets.width, targets.height, opqDepthFmt)) {
                        const uint32_t slotIdx = hook.mRdSpliceCursor % kRdSpliceSlots;
                        auto& slot = hook.mRdSpliceRing[slotIdx];

                        bool fenceWaitOk = true;
                        if (slot.fenceValue > hook.mRdSpliceFence->GetCompletedValue()) {
                            if (SUCCEEDED(hook.mRdSpliceFence->SetEventOnCompletion(slot.fenceValue, hook.mRdSpliceFenceEvent))) {
                                fenceWaitOk = (WaitForSingleObject(hook.mRdSpliceFenceEvent, 2000u) == WAIT_OBJECT_0);
                            } else {
                                fenceWaitOk = false;
                            }
                        }
                        if (!fenceWaitOk) {
                            WriteCalibrationLine("[RD_SPLICE_WARN] Fence wait timed out (2000ms); skipping splice frame safely.");
                            RenderDragonFrontend::Instance().SetLastFrameSpliced(false, false, false, false);
                            hook.mOrigExecuteCommandLists(self, NumCommandLists, ppCommandLists);
                            return;
                        }

                        // w39j2: Forward PBR splice ON by default (restores Nether portals, stained glass, and held items;
                        // final_post.hlsl preserves VibrantPT 16x16 ray-traced water on mRdC7 water pixels). Set VIBRANTPT_RD_FORWARD=0 to disable.
                        static const bool sRdForwardEnabled = []() noexcept {
                            char fb[16]{};
                            const DWORD n = GetEnvironmentVariableA("VIBRANTPT_RD_FORWARD", fb, sizeof(fb));
                            return !(n > 0u && fb[0] == '0');
                        }();
                        const int baseGbufIdx = hasTranslucentSplice ? transIdx : opaqueIdx;
                        int selIdx = -1;
                        int ssrCompIdx = -1;
                        int fwdBegBarrierIdx = -1;
                        fwdBegIdx = -1;
                        fwdEndIdx = -1;
                        uint32_t resolvedFwdEndState = 0u;
                        for (UINT fi = 0u; fi < NumCommandLists; ++fi) {
                            const int ii = static_cast<int>(fi);
                            auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[fi]);
                            if (targets.selectionOutlineCmdList != nullptr && gcl == targets.selectionOutlineCmdList) {
                                selIdx = ii;
                            }
                            if (ii > baseGbufIdx && ii < preHudIdx) {
                                if (const uint32_t endSt = rdFeIdx.GetForwardEndAfterState(gcl); endSt != 0u) {
                                    fwdEndIdx = ii;
                                    resolvedFwdEndState = endSt;
                                }
                            }
                        }
                        if (fwdEndIdx >= 0 && resolvedFwdEndState != 0u) {
                            targets.forwardEndAfterState = resolvedFwdEndState;
                        }
                        if (selIdx > fwdEndIdx && selIdx < preHudIdx && targets.selectionOutlineEndAfterState != 0u) {
                            fwdEndIdx = selIdx;
                            targets.forwardEndAfterState = targets.selectionOutlineEndAfterState;
                        }
                        for (UINT fi = 0u; fi < NumCommandLists; ++fi) {
                            const int ii = static_cast<int>(fi);
                            if (ii <= baseGbufIdx || ii > fwdEndIdx) continue;
                            auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[fi]);
                            if (ii < fwdEndIdx && (rdFeIdx.IsSsrCompositeCmdList(gcl) || gcl == targets.ssrCompositeCmdList)) {
                                ssrCompIdx = ii;
                            }
                            if (rdFeIdx.IsForwardBeginCmdList(gcl) || gcl == targets.forwardBeginCmdList) {
                                fwdBegBarrierIdx = ii;
                            }
                        }
                        constexpr uint32_t kFwdPreBarrierState = static_cast<uint32_t>(
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                            D3D12_RESOURCE_STATE_COPY_SOURCE);
                        if (fwdBegBarrierIdx > baseGbufIdx) {
                            fwdBegIdx = fwdBegBarrierIdx;
                        }
                        if (ssrCompIdx > baseGbufIdx && (ssrCompIdx + 1) <= fwdEndIdx) {
                            // w40-B2: Blit mHdrTarget -> deferredHdr right after SSR composite (before World Forward CMD[69..74]: BeaconBeam, glass, portals, banners, cauldron water, particles)!
                            fwdBegIdx = ssrCompIdx + 1;
                        }
                        if (selIdx > baseGbufIdx && (selIdx + 1) <= fwdEndIdx) {
                            // v1.3 W2: Always run listCPre AFTER selIdx (at selIdx + 1) so it snapshots the (220,220,220)
                            // selection outline to t12 and wipes deferredHdr clean before World Forward & CSBloomPrefilter!
                            if (ssrCompIdx <= baseGbufIdx || fwdBegIdx <= selIdx) {
                                fwdBegIdx = selIdx + 1;
                            }
                        }
                        if (fwdBegIdx > baseGbufIdx) {
                            if (fwdBegIdx == fwdBegBarrierIdx) {
                                targets.forwardBeginBeforeState = kFwdPreBarrierState;
                            } else if (selIdx >= 0 && fwdBegIdx == (selIdx + 1) && targets.selectionOutlineEndAfterState != 0u) {
                                targets.forwardBeginBeforeState = targets.selectionOutlineEndAfterState;
                            } else {
                                targets.forwardBeginBeforeState = static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET);
                            }
                        }
                        const bool deferredHdrSizeOk = targets.deferredHdrSeenThisFrame &&
                            (targets.deferredHdr != nullptr) &&
                            (targets.deferredHdr->GetDesc().Width == targets.width) &&
                            (targets.deferredHdr->GetDesc().Height == targets.height);
                        const bool hasForwardSplice =
                            sRdForwardEnabled &&
                            deferredHdrSizeOk && (targets.forwardBeginBeforeState != 0u) &&
                            (fwdBegIdx > baseGbufIdx) && (fwdEndIdx >= fwdBegIdx) && (fwdEndIdx < preHudIdx);
                        if (selIdx >= 0) { static std::atomic<uint32_t> sSelO{0u}; if (sSelO.fetch_add(1u, std::memory_order_relaxed) < 3u) { char b[256]{}; std::snprintf(b, sizeof(b), "[RD_SEL_ORDER] sel=%d opq=%d trans=%d ssr=%d fwdBeg=%d fwdEnd=%d preHud=%d selEndSt=0x%X hasFwd=%d n=%u", selIdx, opaqueIdx, transIdx, ssrCompIdx, fwdBegIdx, fwdEndIdx, preHudIdx, targets.selectionOutlineEndAfterState, hasForwardSplice ? 1 : 0, NumCommandLists); D3D12Runtime::LogInfoLine(b); } }
                        if (hasForwardSplice) {
                            static bool sLoggedFwd = false;
                            if (!sLoggedFwd) {
                                sLoggedFwd = true;
                                char fbuf[224]{};
                                std::snprintf(fbuf, sizeof(fbuf),
                                    "[RD_FWD_SPLICE] Active! fwdBegIdx=%d fwdEndIdx=%d preState=0x%X postState=0x%X deferredHdr=%p",
                                    fwdBegIdx, fwdEndIdx, targets.forwardBeginBeforeState, targets.forwardEndAfterState,
                                    static_cast<void*>(targets.deferredHdr));
                                WriteCalibrationLine(fbuf);
                            }
                        }
                        // earliestActorScan: pick earliest ActorPrepass list in GPU order (fixes chest bevel flicker
                        // and also snapshots pre-clear S8 bit 0x80 from MeshFallbackPrepass before CMD[15] clears stencil!)
                        int actorIdx  = -1;
                        int meshFbIdx = -1;
                        const UINT maxActorScan = (opaqueIdx > 0) ? static_cast<UINT>(opaqueIdx) : NumCommandLists;
                        for (UINT ai = 0u; ai < maxActorScan; ++ai) {
                            auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[ai]);
                            if (actorIdx < 0 &&
                                ((targets.firstActorPrepassCmdList != nullptr && ppCommandLists[ai] == targets.firstActorPrepassCmdList) ||
                                 RenderDragonFrontend::Instance().IsCommandListActorPrepassOnOpaque(gcl))) {
                                actorIdx = static_cast<int>(ai);
                            }
                            if (RenderDragonFrontend::Instance().IsCommandListMeshFallbackPrepass(gcl)) {
                                meshFbIdx = static_cast<int>(ai);
                            }
                        }
                        const bool hasPreActorCopy        = (actorIdx >= 0 && actorIdx < opaqueIdx);
                        const bool hasPreClearStencilCopy = hasPreActorCopy || (meshFbIdx >= 0 && meshFbIdx < opaqueIdx);
                        bool openA0 = false, openA = false, openA2 = false, openCPre = false, openC = false, openB = false;
                        auto resetPair = [](ID3D12CommandAllocator* a, ID3D12GraphicsCommandList4* l, bool& opened) noexcept -> bool {
                            if (a == nullptr || l == nullptr) return false;
                            if (FAILED(a->Reset()) || FAILED(l->Reset(a, nullptr))) return false;
                            opened = true;
                            return true;
                        };
                        const bool resetOk =
                            (!hasPreClearStencilCopy || resetPair(slot.allocA0.Get(), slot.listA0.Get(), openA0)) &&
                            resetPair(slot.allocA.Get(), slot.listA.Get(), openA) &&
                            (!hasTranslucentSplice || resetPair(slot.allocA2.Get(), slot.listA2.Get(), openA2)) &&
                            (!hasForwardSplice || (resetPair(slot.allocCPre.Get(), slot.listCPre.Get(), openCPre) &&
                                                   resetPair(slot.allocC.Get(), slot.listC.Get(), openC))) &&
                            resetPair(slot.allocB.Get(), slot.listB.Get(), openB);

                        const bool recordedOk = resetOk &&
                            hook.RecordRdSpliceLists(
                                slot.listA0.Get(), slot.listA.Get(), slot.listA2.Get(),
                                slot.listCPre.Get(), slot.listC.Get(), slot.listB.Get(),
                                targets, hasPreActorCopy, hasPreClearStencilCopy, hasTranslucentSplice, hasForwardSplice,
                                ppCommandLists,
                                hasPreActorCopy ? static_cast<uint32_t>(actorIdx) : 0u,
                                hasTranslucentSplice ? static_cast<uint32_t>(transIdx) : static_cast<uint32_t>(opaqueIdx)
                            );
                        if (recordedOk) {
                            static const bool sSkipShadowsEnv = []() noexcept {
                                char buf[16]{};
                                const DWORD n = GetEnvironmentVariableA("VIBRANTPT_RD_SKIP_SHADOWS", buf, sizeof(buf));
                                return (n > 0u && buf[0] == '1');
                            }();
                            const bool sSkipShadows = sSkipShadowsEnv || core::SettingsStore::Instance().Snapshot().skipNativeShadows;
                            static const bool sSkipDeadVv = []() noexcept {
                                char vb[16]{};
                                const DWORD n = GetEnvironmentVariableA("VIBRANTPT_RD_SKIP_VV", vb, sizeof(vb));
                                return !(n > 0u && vb[0] == '0');
                            }();
                            static bool sLoggedSkip = false;
                            uint32_t skippedCount = 0u;
                            uint32_t skippedVvCount = 0u;
                            std::vector<ID3D12CommandList*> spliced;
                            spliced.reserve(NumCommandLists + 5u);
                            auto& rdFe = RenderDragonFrontend::Instance();
                            for (UINT i = 0u; i < NumCommandLists; ++i) {
                                const bool isAnchorIdx =
                                    static_cast<int>(i) == actorIdx ||
                                    static_cast<int>(i) == meshFbIdx ||
                                    static_cast<int>(i) == opaqueIdx ||
                                    static_cast<int>(i) == transIdx ||
                                    static_cast<int>(i) == fwdBegIdx ||
                                    static_cast<int>(i) == fwdEndIdx ||
                                    static_cast<int>(i) == preHudIdx;
                                auto* gclSkip = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[i]);
                                if (!isAnchorIdx && sSkipShadows && rdFe.IsShadowOnlyCmdList(gclSkip)) {
                                    ++skippedCount;
                                    continue;
                                }
                                if (!isAnchorIdx && sSkipDeadVv && rdFe.IsDeadVvOnlyCmdList(gclSkip)) {
                                    ++skippedVvCount;
                                    continue;
                                }
                                if (hasPreActorCopy && static_cast<int>(i) == actorIdx) {
                                    spliced.push_back(slot.listA0.Get());
                                }
                                if (hasForwardSplice && static_cast<int>(i) == fwdBegIdx) {
                                    spliced.push_back(slot.listCPre.Get());
                                }
                                spliced.push_back(ppCommandLists[i]);
                                if (!hasPreActorCopy && hasPreClearStencilCopy && static_cast<int>(i) == meshFbIdx) {
                                    spliced.push_back(slot.listA0.Get());
                                }
                                if (static_cast<int>(i) == opaqueIdx) {
                                    spliced.push_back(slot.listA.Get());
                                } else if (hasTranslucentSplice && static_cast<int>(i) == transIdx) {
                                    spliced.push_back(slot.listA2.Get());
                                } else if (hasForwardSplice && static_cast<int>(i) == fwdEndIdx) {
                                    spliced.push_back(slot.listC.Get());
                                } else if (static_cast<int>(i) == preHudIdx) {
                                    spliced.push_back(slot.listB.Get());
                                }
                            }
                            if ((skippedCount > 0u || skippedVvCount > 0u) && !sLoggedSkip) {
                                sLoggedSkip = true;
                                char skBuf[128]{};
                                std::snprintf(skBuf, sizeof(skBuf), "[RD_PASS_SKIP] skippedShadowLists=%u skippedVvLists=%u", skippedCount, skippedVvCount);
                                WriteCalibrationLine(skBuf);
                            }
                            rdFe.SetLastFrameSpliced(true, sSkipShadows, sSkipDeadVv, hasForwardSplice);
                            {
                                std::lock_guard<std::mutex> lk(hook.mMutex);
                                hook.mRdSplicedThisFrame = true;
                            }
                            hook.mOrigExecuteCommandLists(self, static_cast<UINT>(spliced.size()), spliced.data());
                            const uint64_t nextFenceVal = hook.mRdSpliceFenceVal + 1ull;
                            if (SUCCEEDED(self->Signal(hook.mRdSpliceFence.Get(), nextFenceVal))) {
                                hook.mRdSpliceFenceVal = nextFenceVal;
                                slot.fenceValue        = nextFenceVal;
                            }
                            hook.mRdSpliceCursor = (slotIdx + 1u) % kRdSpliceSlots;
                            return;
                        } else {
                            // Close any command lists that were left OPEN on reset short-circuit or early RecordRdSpliceLists abort
                            // so future ring wraparound never hits E_FAIL on Reset()!
                            if (openA0   && slot.listA0)   slot.listA0->Close();
                            if (openA    && slot.listA)    slot.listA->Close();
                            if (openA2   && slot.listA2)   slot.listA2->Close();
                            if (openCPre && slot.listCPre) slot.listCPre->Close();
                            if (openC    && slot.listC)    slot.listC->Close();
                            if (openB    && slot.listB)    slot.listB->Close();
                            resizeSkipReason = "recordFailed";
                            WriteCalibrationLine("[RD_SPLICE_ERR] Alloc/List Reset or RecordRdSpliceLists failed");
                        }
                    } else {
                        resizeSkipReason = "ensureResFailed";
                        WriteCalibrationLine("[RD_SPLICE_ERR] EnsureRdSpliceResources failed");
                    }
                }
                static const char* sLastResizeSkipReason = nullptr;
                static uint32_t    sLastResizeSkipTw     = 0u;
                static uint32_t    sLastResizeSkipTh     = 0u;
                static uint32_t    sLastResizeSkipSw     = 0u;
                static uint32_t    sLastResizeSkipSh     = 0u;
                static uint64_t    sLastResizeSkipEpoch  = 0ull;
                const uint64_t     curSkipEpoch          = D3D12Runtime::WorldResetEpoch();
                if (resizeSkipReason == nullptr) {
                    sLastResizeSkipReason = nullptr;
                } else if (hook.mResizeSkipLogFrames > 0u && NumCommandLists >= 16u) {
                    const bool stateChanged = (sLastResizeSkipReason == nullptr) ||
                        (std::strcmp(sLastResizeSkipReason, resizeSkipReason) != 0) ||
                        (sLastResizeSkipTw != targets.width) || (sLastResizeSkipTh != targets.height) ||
                        (sLastResizeSkipSw != hook.mFrameRes.outputWidth) || (sLastResizeSkipSh != hook.mFrameRes.outputHeight) ||
                        (sLastResizeSkipEpoch != curSkipEpoch);
                    if (stateChanged) {
                        sLastResizeSkipReason = resizeSkipReason;
                        sLastResizeSkipTw     = targets.width;
                        sLastResizeSkipTh     = targets.height;
                        sLastResizeSkipSw     = hook.mFrameRes.outputWidth;
                        sLastResizeSkipSh     = hook.mFrameRes.outputHeight;
                        sLastResizeSkipEpoch  = curSkipEpoch;
                        char rsk[256]{};
                        std::snprintf(rsk, sizeof(rsk),
                            "[RESIZE_SKIP] frame=%u reason=%s targets=%ux%u swap=%ux%u preHud=%d fwd=%p opaqueDraws=%u",
                            hook.mFrameIndex, resizeSkipReason, targets.width, targets.height,
                            hook.mFrameRes.outputWidth, hook.mFrameRes.outputHeight,
                            hasPreHud ? 1 : 0, static_cast<void*>(targets.deferredHdr), targets.opaquePrepassDraws);
                        WriteCalibrationLine(rsk);
                    }
                }
            } else if (hook.mResizeSkipLogFrames > 0u && NumCommandLists >= 16u) {
                static const char* sLastMissSkipReason = nullptr;
                static uint32_t    sLastMissSkipTw     = 0u;
                static uint32_t    sLastMissSkipTh     = 0u;
                static uint32_t    sLastMissSkipSw     = 0u;
                static uint32_t    sLastMissSkipSh     = 0u;
                static uint64_t    sLastMissSkipEpoch  = 0ull;
                const uint64_t     curMissEpoch        = D3D12Runtime::WorldResetEpoch();
                const char* missReason = !camReady ? "noCam" : (!hasGbuf ? "noGbuf" : (!hasPreHud ? "noPreHud" : "noDoneCmds"));
                const bool missChanged = (sLastMissSkipReason == nullptr) ||
                    (std::strcmp(sLastMissSkipReason, missReason) != 0) ||
                    (sLastMissSkipTw != targets.width) || (sLastMissSkipTh != targets.height) ||
                    (sLastMissSkipSw != hook.mFrameRes.outputWidth) || (sLastMissSkipSh != hook.mFrameRes.outputHeight) ||
                    (sLastMissSkipEpoch != curMissEpoch);
                if (missChanged) {
                    sLastMissSkipReason = missReason;
                    sLastMissSkipTw     = targets.width;
                    sLastMissSkipTh     = targets.height;
                    sLastMissSkipSw     = hook.mFrameRes.outputWidth;
                    sLastMissSkipSh     = hook.mFrameRes.outputHeight;
                    sLastMissSkipEpoch  = curMissEpoch;
                    char rsk[256]{};
                    std::snprintf(rsk, sizeof(rsk),
                        "[RESIZE_SKIP] frame=%u reason=%s targets=%ux%u swap=%ux%u g0=%p d0=%p preHud=%p",
                        hook.mFrameIndex, missReason, targets.width, targets.height,
                        hook.mFrameRes.outputWidth, hook.mFrameRes.outputHeight,
                        static_cast<void*>(targets.gbuf0Uint16), static_cast<void*>(targets.opaqueDepth),
                        static_cast<void*>(targets.preHudLdr));
                    WriteCalibrationLine(rsk);
                }
            }

            // Co-Loaded Simple/Fancy Mode Path (Phase 2 BedrockLOD + Phase 5 SimpleGBufferFrontend):
            // When Vibrant Visuals 3-MRT G-buffers are absent, drive BedrockLOD (and optional Phase 5 GPU terrain)
            // directly onto Mojang's Simple/Fancy SceneColor + SceneDepth strictly AFTER ALL world scene lists
            // in exact GPU submission order, and strictly BEFORE held-item depth clear / MSAA resolve / HUD.
            if (camReady && !hasGbuf && targets.simpleSeenThisFrame &&
                targets.simpleColor != nullptr && targets.simpleDepth != nullptr) {
                const auto curSfCfg = core::SettingsStore::Instance().Snapshot();
                const bool wantSimpleFe = curSfCfg.enableSimpleFrontend || SimpleGBufferFrontend::IsEnvOptInEnabled();
                SimpleGBufferFrontend::Instance().SetEnabled(wantSimpleFe, true);
                const bool runSimpleFe = SimpleGBufferFrontend::Instance().IsEnabled();
                const bool runLod      = interop::InteropHost::Instance().HasProvider();

                // Scan ppCommandLists in TRUE GPU submission order (immune to parallel worker recording order!)
                // Partition [0 .. firstResolveIdx) into depth segments split at every ClearDepthStencilView (H).
                // Mojang Simple mode often emits: [early/sky S] -> [H+world S..S (hundreds of draws)] -> [H+hand S (few draws)] -> [R resolve].
                // Pick the depth segment with the LARGEST total draw count on simpleColor (the true world pass!),
                // and splice strictly AFTER the last S list of that winning world segment (before held item H and resolve R).
                auto& rdFeSf = RenderDragonFrontend::Instance();
                // Disarm Vibrant Visuals splice/skip flags immediately on live VV -> Simple switches.
                rdFeSf.SetLastFrameSpliced(false, false, false, false);
                int firstResolveIdx = static_cast<int>(NumCommandLists);
                int firstStopIdx    = -1;
                int firstSceneIdx = -1;
                int lastSceneIdx    = -1;
                uint32_t winSegDraws = 0u;
                if (runSimpleFe || runLod) {
                    for (UINT i = 0u; i < NumCommandLists; ++i) {
                        auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[i]);
                        if (rdFeSf.IsSimpleResolveCmdList(gcl)) {
                            firstResolveIdx = static_cast<int>(i);
                            break;
                        }
                    }
                    int      curSegFirstS  = -1;
                    int      curSegLastS   = -1;
                    uint32_t curSegDraws   = 0u;
                    uint32_t curSegSCount  = 0u;
                    bool     curSegHasS    = false;
                    bool     curSegHasH    = false;
                    bool     curSegHasUi   = false;
                    int      bestSegFirstS = -1;
                    int      bestSegLastS  = -1;
                    uint32_t bestSegDraws  = 0u;
                    uint32_t bestSegSCount = 0u;
                    bool     bestSegHasH   = false;
                    bool     bestSegHasUi  = false;
                    int      bestSegStop   = firstResolveIdx;

                    auto flushSeg = [&](int stopAt) noexcept {
                        if (!curSegHasS) return;
                        bool better = (bestSegLastS < 0);
                        if (!better) {
                            if (curSegHasUi != bestSegHasUi) {
                                better = !curSegHasUi; // Never anchor world blit after a UI/Pause-Menu segment
                            } else if (curSegDraws != bestSegDraws) {
                                better = (curSegDraws > bestSegDraws);
                            } else if (curSegHasH != bestSegHasH) {
                                better = curSegHasH; // Prefer first world ClearDepth segment over pre-clear init
                            } else if (curSegSCount != bestSegSCount) {
                                better = (curSegSCount > bestSegSCount);
                            }
                            // Equal 0-draw ties keep the EARLIER world segment (never jump onto post-world hand/UI pass)
                        }
                        if (better) {
                            bestSegFirstS = curSegFirstS;
                            bestSegLastS  = curSegLastS;
                            bestSegDraws  = curSegDraws;
                            bestSegSCount = curSegSCount;
                            bestSegHasH   = curSegHasH;
                            bestSegHasUi  = curSegHasUi;
                            bestSegStop   = stopAt;
                        }
                    };

                    for (int i = 0; i < firstResolveIdx; ++i) {
                        auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[i]);
                        const bool isH = rdFeSf.IsSimpleHandClearCmdList(gcl);
                        const bool isS = rdFeSf.IsSimpleSceneCmdList(gcl);
                        if (isH) {
                            if (curSegHasS) {
                                flushSeg(i);
                                curSegFirstS = -1;
                                curSegLastS  = -1;
                                curSegDraws  = 0u;
                                curSegSCount = 0u;
                                curSegHasS   = false;
                                curSegHasUi  = false;
                            }
                            curSegHasH = true;
                        }
                        if (isS) {
                            if (!curSegHasS) curSegFirstS = i;
                            curSegHasS  = true;
                            curSegLastS = i;
                            ++curSegSCount;
                            curSegDraws += rdFeSf.GetSimpleSceneDrawCount(gcl);
                            if (rdFeSf.HasSimpleUiDraws(gcl)) curSegHasUi = true;
                        }
                    }
                    flushSeg(firstResolveIdx);

                    firstSceneIdx = bestSegFirstS;
                    lastSceneIdx  = bestSegLastS;
                    firstStopIdx  = bestSegStop;
                    winSegDraws   = bestSegDraws;
                }
                const UINT insertPos = (lastSceneIdx >= 0) ? static_cast<UINT>(lastSceneIdx + 1)
                                     : ((firstResolveIdx > 0 && firstResolveIdx < static_cast<int>(NumCommandLists))
                                            ? static_cast<UINT>(firstResolveIdx)
                                            : UINT_MAX);
                if (insertPos != UINT_MAX && insertPos <= NumCommandLists &&
                    hook.mDevice != nullptr && hook.mDevice->GetDeviceRemovedReason() == S_OK) {
                    ScopedInternalGuard guard;
                    hook.ProcessPendingWorldResetOnRenderThread();
                    const DXGI_FORMAT opqDepthFmt = targets.simpleDepth->GetDesc().Format;
                    if (hook.EnsureRdSpliceResources(targets.simpleWidth, targets.simpleHeight, opqDepthFmt)) {
                        const uint32_t slotIdx = hook.mRdSpliceCursor % kRdSpliceSlots;
                        auto& slot = hook.mRdSpliceRing[slotIdx];
                        bool fenceOk = true;
                        const uint64_t completedFence = hook.mRdSpliceFence->GetCompletedValue();
                        if (slot.fenceValue > completedFence) {
                            if (SUCCEEDED(hook.mRdSpliceFence->SetEventOnCompletion(slot.fenceValue, hook.mRdSpliceFenceEvent))) {
                                fenceOk = (WaitForSingleObject(hook.mRdSpliceFenceEvent, 2000u) == WAIT_OBJECT_0);
                            } else {
                                fenceOk = false;
                            }
                        }
                        if (fenceOk && slot.allocA && slot.listA &&
                            SUCCEEDED(slot.allocA->Reset()) && SUCCEEDED(slot.listA->Reset(slot.allocA.Get(), nullptr))) {
                            // Match VV steady-state FIFO camera pop (front/pop_front) so Simple-mode terrain/depth
                            // locks 1:1 to Mojang's frame-N entities/banners/chests/pots (drain only on startup/resize/gap).
                            camera::CameraHistoryTracker camSnap{};
                            uint32_t sfFrameIdx = 0u;
                            {
                                std::lock_guard<std::mutex> lock(hook.mMutex);
                                if (!g_PendingCamQueue.empty()) {
                                    const bool frameGap  = (g_RdLastSpliceFrame != 0u) &&
                                                           (hook.mFrameIndex < g_RdLastSpliceFrame || (hook.mFrameIndex - g_RdLastSpliceFrame) > 2u);
                                    const bool hardDrain = g_RdNeedsCamDrain.exchange(false, std::memory_order_acq_rel) || frameGap;
                                    PendingCameraFrame f{};
                                    if (hardDrain) {
                                        f = g_PendingCamQueue.back();
                                        g_PendingCamQueue.clear();
                                    } else {
                                        // Trim backlog during world-load hitches without starving FIFO phase for frame N+1!
                                        while (g_PendingCamQueue.size() > 2u) {
                                            g_PendingCamQueue.pop_front();
                                        }
                                        f = g_PendingCamQueue.front();
                                        g_PendingCamQueue.pop_front();
                                    }
                                    g_RdLastSpliceFrame = hook.mFrameIndex;
                                    hook.mCamera.SetCurrentCamera(
                                        f.view, f.proj, f.pos,
                                        f.nearP, f.farP, f.fov, f.aspect, f.depthInverted
                                    );
                                    hook.mCameraUpdated = true;
                                }
                                camSnap    = hook.mCamera;
                                sfFrameIdx = hook.mFrameIndex;
                            }
                            const uint64_t nextFenceVal = hook.mRdSpliceFenceVal + 1ull;
                            bool recordedAny = false;

                            D3D12_RESOURCE_STATES curColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
                            D3D12_RESOURCE_STATES curDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                            for (int bi = static_cast<int>(insertPos) - 1; bi >= 0; --bi) {
                                auto* gclB = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[bi]);
                                if (rdFeSf.TryGetSimpleColorStateAfter(gclB, curColorState)) break;
                            }
                            for (int bi = static_cast<int>(insertPos) - 1; bi >= 0; --bi) {
                                auto* gclB = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[bi]);
                                if (rdFeSf.TryGetSimpleDepthStateAfter(gclB, curDepthState)) break;
                            }

                            // 1. Phase 5C Full DXR Path Tracing + DLSS-RR + FinalPost + BedrockLOD on Simple Mode!
                            //    Falls back cleanly to lightweight lit-albedo GPU terrain + BedrockLOD if disabled or non-RTX.
                            bool didSimplePt = false;
                            if (runSimpleFe && curSfCfg.enableSimplePathTracing) {
                                const bool hasActorRange = (firstSceneIdx >= 0 && lastSceneIdx >= firstSceneIdx);
                                didSimplePt = hook.RecordSimplePtSplice(
                                    slot.listA.Get(), targets, camSnap, sfFrameIdx, slotIdx,
                                    completedFence, nextFenceVal, curColorState, curDepthState, runLod,
                                    hasActorRange ? ppCommandLists : nullptr,
                                    hasActorRange ? static_cast<uint32_t>(firstSceneIdx) : 0u,
                                    hasActorRange ? static_cast<uint32_t>(lastSceneIdx) : 0u
                                );
                                if (didSimplePt) {
                                    recordedAny = true;
                                }
                            }
                            if (!didSimplePt && runSimpleFe &&
                                SimpleGBufferFrontend::Instance().EnsureRenderTargets(targets.simpleWidth, targets.simpleHeight)) {
                                abi::FrameConstants sfFc{};
                                camSnap.FillFrameConstants(sfFc, camera::JitterSample{}, sfFrameIdx,
                                                           targets.simpleWidth, targets.simpleHeight,
                                                           targets.simpleWidth, targets.simpleHeight, 0u);
                                if (SimpleGBufferFrontend::Instance().ExecuteFrame(
                                        slot.listA.Get(),
                                        camSnap,
                                        camera::JitterSample{},
                                        sfFrameIdx,
                                        slotIdx,
                                        completedFence,
                                        nextFenceVal,
                                        targets.simpleDepth,
                                        curDepthState,
                                        targets.simpleWidth,
                                        targets.simpleHeight,
                                        camSnap.IsDepthInverted(),
                                        targets.simpleColor,
                                        targets.simpleColorFmt,
                                        curColorState,
                                        sfFc.sunDir,
                                        sfFc.skyHorizon)) {
                                    recordedAny = true;
                                }
                            }

                            // 2. Co-Loaded BedrockLOD Distant Horizon in Simple/Fancy mode (when not already composited inside Phase 5C FinalPost)
                            const auto depDesc = targets.simpleDepth->GetDesc();
                            const bool depthSrvOk = ((depDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0u);
                            if (!didSimplePt && runLod && depthSrvOk) {
                                abi::FrameConstants lodFc{};
                                camSnap.FillFrameConstants(lodFc, camera::JitterSample{}, sfFrameIdx,
                                                           targets.simpleWidth, targets.simpleHeight,
                                                           targets.simpleWidth, targets.simpleHeight, 0u);
                                BedrockLodFrameInputV1 lodIn{};
                                lodIn.structSize = sizeof(BedrockLodFrameInputV1);
                                lodIn.abiVersion = BEDROCK_MOD_INTEROP_ABI_V2;
                                std::memcpy(lodIn.viewMatrix, camSnap.View(), sizeof(lodIn.viewMatrix));
                                std::memcpy(lodIn.projMatrixUnjittered, camSnap.Proj(), sizeof(lodIn.projMatrixUnjittered));
                                std::memcpy(lodIn.cameraPos, camSnap.CameraPos(), sizeof(lodIn.cameraPos));
                                lodIn.nearPlane       = camSnap.NearPlane();
                                lodIn.farPlane        = camSnap.FarPlane();
                                lodIn.fovRadians      = camSnap.FovRadians();
                                lodIn.aspectRatio     = (targets.simpleHeight > 0u)
                                    ? (static_cast<float>(targets.simpleWidth) / static_cast<float>(targets.simpleHeight))
                                    : camSnap.AspectRatio();
                                lodIn.depthInverted   = camSnap.IsDepthInverted() ? 1u : 0u;
                                const auto curTel     = core::SettingsStore::Instance().Telemetry();
                                lodIn.dimensionId     = curTel.activeDimensionId;
                                lodIn.sunDir[0]       = lodFc.sunDir[0];
                                lodIn.sunDir[1]       = lodFc.sunDir[1];
                                lodIn.sunDir[2]       = lodFc.sunDir[2];
                                lodIn.sunRadiance[0]  = lodFc.sunRadiance[0];
                                lodIn.sunRadiance[1]  = lodFc.sunRadiance[1];
                                lodIn.sunRadiance[2]  = lodFc.sunRadiance[2];
                                lodIn.sunElevationSin = lodFc.sunRadiance[3];
                                lodIn.skyZenith[0]    = lodFc.skyZenith[0];
                                lodIn.skyZenith[1]    = lodFc.skyZenith[1];
                                lodIn.skyZenith[2]    = lodFc.skyZenith[2];
                                lodIn.rainLevel       = lodFc.skyZenith[3];
                                lodIn.skyHorizon[0]   = lodFc.skyHorizon[0];
                                lodIn.skyHorizon[1]   = lodFc.skyHorizon[1];
                                lodIn.skyHorizon[2]   = lodFc.skyHorizon[2];
                                lodIn.fogColor[0]     = lodFc.skyHorizon[0];
                                lodIn.fogColor[1]     = lodFc.skyHorizon[1];
                                lodIn.fogColor[2]     = lodFc.skyHorizon[2];
                                lodIn.timeOfDayNorm   = lodFc.skyHorizon[3];
                                lodIn.thunderLevel    = curTel.activeThunderLevel;
                                lodIn.detectedNativeRenderDistBlocks = std::clamp(interop::InteropHost::Instance().DetectedNativeDistBlocks(), 96.0f, 1024.0f);
                                lodIn.vramTier        = (curSfCfg.simulate4GbVram || interop::InteropHost::Instance().VramTier() != 0u) ? 1u : 0u;
                                lodIn.preExposure     = 1.0f;
                                lodIn.frameIndex      = sfFrameIdx;
                                lodIn.frameTimeSec    = static_cast<float>(sfFrameIdx) * (1.0f / 60.0f);
                                lodIn.bypassToNativeVv = 1u;
                                lodIn.lodRadianceScale = 1.0f;
                                lodIn.nightRadianceScale = 1.0f;
                                lodIn.waterReflExposure  = 1.0f;
                                lodIn.cloudAltitudeBlocks = 192.0f;
                                interop::InteropHost::Instance().NotifyCameraAndEnv(lodIn);

                                constexpr D3D12_RESOURCE_STATES kDepSrvState =
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                                D3D12_RESOURCE_BARRIER dToSrv{};
                                dToSrv.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                dToSrv.Transition.pResource   = targets.simpleDepth;
                                dToSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                dToSrv.Transition.StateBefore = curDepthState;
                                dToSrv.Transition.StateAfter  = kDepSrvState;
                                if (curDepthState != kDepSrvState) {
                                    slot.listA->ResourceBarrier(1u, &dToSrv);
                                }

                                BedrockLodRenderContextV1 lodCtx{};
                                lodCtx.structSize             = sizeof(BedrockLodRenderContextV1);
                                lodCtx.abiVersion             = BEDROCK_MOD_INTEROP_ABI_V1;
                                lodCtx.outputWidth            = targets.simpleWidth;
                                lodCtx.outputHeight           = targets.simpleHeight;
                                lodCtx.frameIndex             = sfFrameIdx;
                                lodCtx.d3d12YDown             = 1u;
                                lodCtx.inNativeVvBypass       = 1u;
                                lodCtx.nativeOpaqueDepth      = targets.simpleDepth;
                                lodCtx.nativeTranslucentDepth = targets.simpleDepth;
                                BedrockLodOutputsV1 lodOut{};
                                if (interop::InteropHost::Instance().RecordLodPasses(hook.mDevice, slot.listA.Get(), lodCtx, lodOut) &&
                                    lodOut.hasValidOutput != 0u) {
                                    using FnCompSf = int(*)(ID3D12Device*, ID3D12GraphicsCommandList*, uint32_t,
                                                            ID3D12Resource*, uint32_t, uint32_t,
                                                            ID3D12Resource*, uint32_t,
                                                            const BedrockLodOutputsV1*, uint32_t, uint32_t, uint32_t);
                                    static FnCompSf sCompSfFn = []() noexcept -> FnCompSf {
                                        if (HMODULE hLod = ::GetModuleHandleW(L"BedrockLOD.dll")) {
                                            return reinterpret_cast<FnCompSf>(::GetProcAddress(hLod, "BedrockLOD_CompositeSimpleFancy"));
                                        }
                                        return nullptr;
                                    }();
                                    if (sCompSfFn != nullptr) {
                                        if (sCompSfFn(
                                                hook.mDevice, slot.listA.Get(), slotIdx,
                                                targets.simpleColor, static_cast<uint32_t>(targets.simpleColorFmt),
                                                static_cast<uint32_t>(curColorState),
                                                targets.simpleDepth, static_cast<uint32_t>(kDepSrvState),
                                                &lodOut, targets.simpleWidth, targets.simpleHeight,
                                                camSnap.IsDepthInverted() ? 1u : 0u) != 0) {
                                            recordedAny = true;
                                        }
                                    }
                                }

                                if (curDepthState != kDepSrvState) {
                                    std::swap(dToSrv.Transition.StateBefore, dToSrv.Transition.StateAfter);
                                    slot.listA->ResourceBarrier(1u, &dToSrv);
                                }
                            }

                            if (recordedAny && SUCCEEDED(slot.listA->Close())) {
                                static int sLastLoggedSfFe = -1;
                                static UINT sLastLoggedInsert = UINT_MAX;
                                const int feFlag = runSimpleFe ? 1 : 0;
                                if (sLastLoggedSfFe != feFlag || sLastLoggedInsert != insertPos) {
                                    sLastLoggedSfFe   = feFlag;
                                    sLastLoggedInsert = insertPos;
                                    const auto ddInfo = targets.simpleDepth->GetDesc();
                                    char sfb[384]{};
                                    std::snprintf(
                                        sfb, sizeof(sfb),
                                        "[RD_SIMPLE_SPLICE] Active! %ux%u fmt=%u depFmt=%u depFlags=0x%X msaa=%u/%u insertPos=%u/%u(lastScene=%d stop=%d draws=%u) lod=%d simpleFe=%d pt=%d",
                                        targets.simpleWidth, targets.simpleHeight,
                                        static_cast<unsigned>(targets.simpleColorFmt),
                                        static_cast<unsigned>(ddInfo.Format), static_cast<unsigned>(ddInfo.Flags),
                                        targets.simpleSampleCount, ddInfo.SampleDesc.Count,
                                        insertPos, NumCommandLists, lastSceneIdx, firstStopIdx, winSegDraws, runLod ? 1 : 0, feFlag, didSimplePt ? 1 : 0
                                    );
                                    WriteCalibrationLine(sfb);
                                    LogInfoLine(sfb);
                                }
                                static uint32_t sLoggedClMapMask = 0u;
                                const uint32_t clBit = (NumCommandLists >= 16u) ? 2u : 1u;
                                if ((sLoggedClMapMask & clBit) == 0u && NumCommandLists >= 8u) {
                                    sLoggedClMapMask |= clBit;
                                    std::string clMap = "[SIMPLE_CL_MAP] n=" + std::to_string(NumCommandLists) +
                                                        " insert=" + std::to_string(insertPos) +
                                                        " winDraws=" + std::to_string(winSegDraws) + " [";
                                    for (UINT ci = 0u; ci < NumCommandLists && ci < 40u; ++ci) {
                                        auto* gcl = static_cast<ID3D12GraphicsCommandList*>(ppCommandLists[ci]);
                                        if (ci > 0u) clMap += ' ';
                                        clMap += std::to_string(ci) + ":";
                                        bool anyT = false;
                                        const bool isS = rdFeSf.IsSimpleSceneCmdList(gcl);
                                        if (isS)                                   { clMap += 'S'; anyT = true; }
                                        if (rdFeSf.IsSimpleHandClearCmdList(gcl))  { clMap += 'H'; anyT = true; }
                                        if (rdFeSf.IsSimpleResolveCmdList(gcl))    { clMap += 'R'; anyT = true; }
                                        if (!anyT) clMap += '.';
                                        if (isS) {
                                            clMap += "(" + std::to_string(rdFeSf.GetSimpleSceneDrawCount(gcl)) + ")";
                                        }
                                    }
                                    clMap += "]";
                                    WriteCalibrationLine(clMap.c_str());
                                    LogInfoLine(clMap.c_str());
                                }
                                std::vector<ID3D12CommandList*> merged;
                                merged.reserve(NumCommandLists + 1u);
                                for (UINT i = 0u; i < insertPos; ++i) merged.push_back(ppCommandLists[i]);
                                merged.push_back(slot.listA.Get());
                                for (UINT i = insertPos; i < NumCommandLists; ++i) merged.push_back(ppCommandLists[i]);
                                hook.mOrigExecuteCommandLists(self, static_cast<UINT>(merged.size()), merged.data());
                                if (SUCCEEDED(self->Signal(hook.mRdSpliceFence.Get(), nextFenceVal))) {
                                    hook.mRdSpliceFenceVal = nextFenceVal;
                                    slot.fenceValue        = nextFenceVal;
                                }
                                hook.mRdSpliceCursor = (slotIdx + 1u) % kRdSpliceSlots;
                                return;
                            } else {
                                slot.listA->Close();
                            }
                        }
                    }
                }
            } else if (!camReady || bypassVv) {
                SimpleGBufferFrontend::Instance().SetEnabled(false, false);
            }

            static std::atomic<uint32_t> sNoGbufWorldFrames{ 0u };
            static std::atomic<bool>     sLoggedSimpleFancy{ false };
            static uint64_t              sLastResetEpochSf = 0ull;
            const uint64_t curEpochSf = D3D12Runtime::WorldResetEpoch();
            if (curEpochSf != sLastResetEpochSf) {
                sLastResetEpochSf = curEpochSf;
                sNoGbufWorldFrames.store(0u, std::memory_order_relaxed);
                sLoggedSimpleFancy.store(false, std::memory_order_relaxed);
                core::SettingsStore::Instance().SetSimpleFancyModeDetected(false);
            }
            if (camReady && hasGbuf) {
                if (sNoGbufWorldFrames.exchange(0u, std::memory_order_relaxed) > 0u ||
                    sLoggedSimpleFancy.exchange(false, std::memory_order_relaxed)) {
                    core::SettingsStore::Instance().SetSimpleFancyModeDetected(false);
                }
            } else if (camReady && !hasGbuf && NumCommandLists >= 16u) {
                const uint32_t nsf = sNoGbufWorldFrames.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (nsf == 60u && !sLoggedSimpleFancy.exchange(true, std::memory_order_acq_rel)) {
                    const char* sfMsg = "[RD_MODE] Vibrant Visuals MRTs absent — world is running in Simple/Fancy graphics mode; check Video Settings or World Resource Packs";
                    WriteCalibrationLine(sfMsg);
                    LogInfoLine(sfMsg);
                    core::SettingsStore::Instance().SetSimpleFancyModeDetected(true);
                }
            }
            if (NumCommandLists >= 16u) {
                // w49: Any unspliced world-scale batch must disarm skipping so preHudLdr can re-lock after resize
                RenderDragonFrontend::Instance().SetLastFrameSpliced(false, false, false);
            }
            static uint32_t sLastDiagState = 0xFFFFFFFFu;
            static uint64_t sLastDiagEpoch = 0ull;
            const uint64_t  curDiagEpoch   = D3D12Runtime::WorldResetEpoch();
            const uint32_t  diagState      =
                (hasGbuf ? 1u : 0u) | (hasPreHud ? 2u : 0u) | (camReady ? 4u : 0u) |
                ((opaqueIdx >= 0) ? 8u : 0u) | ((preHudIdx >= 0) ? 16u : 0u);
            if (hook.mFrameIndex >= 60u && (diagState != sLastDiagState || curDiagEpoch != sLastDiagEpoch)) {
                sLastDiagState = diagState;
                sLastDiagEpoch = curDiagEpoch;
                char diagBuf[256]{};
                std::snprintf(
                    diagBuf, sizeof(diagBuf),
                    "[RD_SPLICE_DIAG] hasGbuf=%d hasPreHud=%d hasCam=%d opaqueCmd=%p preHudCmd=%p opaqueIdx=%d preHudIdx=%d numCmds=%u",
                    hasGbuf ? 1 : 0,
                    hasPreHud ? 1 : 0,
                    camReady ? 1 : 0,
                    static_cast<void*>(targets.opaqueGbufDoneCmdList),
                    static_cast<void*>(targets.preHudDoneCmdList),
                    opaqueIdx,
                    preHudIdx,
                    NumCommandLists
                );
                WriteCalibrationLine(diagBuf);
            }
        }
    }

    hook.mOrigExecuteCommandLists(self, NumCommandLists, ppCommandLists);
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateGraphicsPipelineState(
    ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState
) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreateGraphicsPso(self, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && g_InternalCallDepth == 0 && pDesc != nullptr && ppPipelineState != nullptr && *ppPipelineState != nullptr) {
        RenderDragonFrontend::Instance().OnCreateGraphicsPipelineState(self, pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
        RenderDragonDumper::Instance().TrackGraphicsPso(pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreateComputePipelineState(
    ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState
) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreateComputePso(self, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && g_InternalCallDepth == 0 && pDesc != nullptr && ppPipelineState != nullptr && *ppPipelineState != nullptr) {
        RenderDragonFrontend::Instance().OnCreateComputePipelineState(self, pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
        RenderDragonDumper::Instance().TrackComputePso(pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCreatePipelineState(
    ID3D12Device2* self, const D3D12_PIPELINE_STATE_STREAM_DESC* pDesc, REFIID riid, void** ppPipelineState
) {
    auto& hook = Instance();
    const HRESULT hr = hook.mOrigCreatePipelineState(self, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && g_InternalCallDepth == 0 && pDesc != nullptr && ppPipelineState != nullptr && *ppPipelineState != nullptr) {
        RenderDragonFrontend::Instance().OnCreatePipelineStateStream(static_cast<ID3D12Device*>(self), pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
        RenderDragonDumper::Instance().TrackPipelineStateStream(pDesc, static_cast<ID3D12PipelineState*>(*ppPipelineState));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookCmdListReset(
    ID3D12GraphicsCommandList* self,
    ID3D12CommandAllocator*    pAllocator,
    ID3D12PipelineState*       pInitialState
) {
    auto& hook = Instance();
    ID3D12PipelineState* effectiveInitPso = pInitialState;
    bool needsRefFF = false;
    if (g_InternalCallDepth == 0) {
        hook.ResetCmdListStateFast(self);
        RenderDragonFrontend::Instance().OnCommandListReset(self);
        dxr::ActorGeometryCapture::Instance().OnCmdListReset(self);
        SimpleGBufferFrontend::Instance().OnWeatherCmdListReset(self);
        if (pInitialState != nullptr) {
            RenderDragonFrontend::Instance().OnSetPipelineState(self, pInitialState);
            if (RenderDragonDumper::Instance().IsRecording()) RenderDragonDumper::Instance().RecordSetPipelineState(self, pInitialState);
            if (ID3D12PipelineState* compPso = RenderDragonFrontend::Instance().ResolveCompanionPso(self, pInitialState, &needsRefFF)) {
                effectiveInitPso = compPso;
            }
            if (needsRefFF) {
                auto& st = hook.GetCmdListStateFast(self);
                st.pipelineState        = pInitialState;
                st.stencilRefOverridden = true;
            }
        }
    }
    const HRESULT hr = hook.mOrigCmdListReset(self, pAllocator, effectiveInitPso);
    if (SUCCEEDED(hr) && needsRefFF && hook.mOrigOMSetStencilRef != nullptr) {
        hook.mOrigOMSetStencilRef(self, 0xFFu);
    }
    return hr;
}

void STDMETHODCALLTYPE D3D12Runtime::HookCreateConstantBufferView(
    ID3D12Device*                         self,
    const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE           DestDescriptor
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && pDesc != nullptr && pDesc->BufferLocation != 0ull) {
        dxr::ActorGeometryCapture::Instance().RecordCbvDescriptor(DestDescriptor.ptr, pDesc->BufferLocation);
    }
    hook.mOrigCreateCbv(self, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE D3D12Runtime::HookCopyDescriptors(
    ID3D12Device*                      self,
    UINT                               NumDestDescriptorRanges,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
    const UINT*                        pDestDescriptorRangeSizes,
    UINT                               NumSrcDescriptorRanges,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts,
    const UINT*                        pSrcDescriptorRangeSizes,
    D3D12_DESCRIPTOR_HEAP_TYPE         DescriptorHeapsType
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && DescriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        hook.mCbvDescriptorSize > 0u && NumDestDescriptorRanges > 0u && NumSrcDescriptorRanges > 0u &&
        pDestDescriptorRangeStarts != nullptr && pSrcDescriptorRangeStarts != nullptr) {
        UINT di = 0u, dOff = 0u, si = 0u, sOff = 0u;
        while (di < NumDestDescriptorRanges && si < NumSrcDescriptorRanges) {
            const UINT dSz = (pDestDescriptorRangeSizes != nullptr) ? pDestDescriptorRangeSizes[di] : 1u;
            const UINT sSz = (pSrcDescriptorRangeSizes  != nullptr) ? pSrcDescriptorRangeSizes[si]  : 1u;
            if (dOff >= dSz) { ++di; dOff = 0u; continue; }
            if (sOff >= sSz) { ++si; sOff = 0u; continue; }
            const UINT dRem = dSz - dOff;
            const UINT sRem = sSz - sOff;
            const UINT step = (dRem < sRem) ? dRem : sRem;
            const SIZE_T dstPtr = pDestDescriptorRangeStarts[di].ptr + static_cast<SIZE_T>(dOff) * hook.mCbvDescriptorSize;
            const SIZE_T srcPtr = pSrcDescriptorRangeStarts[si].ptr  + static_cast<SIZE_T>(sOff) * hook.mCbvDescriptorSize;
            dxr::ActorGeometryCapture::Instance().CopyCbvDescriptors(dstPtr, srcPtr, step, hook.mCbvDescriptorSize);
            terrain::TerrainAtlasCapture::Instance().CopySrvDescriptors(dstPtr, srcPtr, step, hook.mCbvDescriptorSize);
            dOff += step;
            sOff += step;
        }
    }
    hook.mOrigCopyDescriptors(
        self, NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes,
        NumSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, DescriptorHeapsType
    );
}

void STDMETHODCALLTYPE D3D12Runtime::HookCopyDescriptorsSimple(
    ID3D12Device*               self,
    UINT                        NumDescriptors,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
    D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
    D3D12_DESCRIPTOR_HEAP_TYPE  DescriptorHeapsType
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && NumDescriptors > 0u) {
        if (DescriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            dxr::ActorGeometryCapture::Instance().CopyCbvDescriptors(
                DestDescriptorRangeStart.ptr, SrcDescriptorRangeStart.ptr, NumDescriptors, hook.mCbvDescriptorSize
            );
            terrain::TerrainAtlasCapture::Instance().CopySrvDescriptors(
                DestDescriptorRangeStart.ptr, SrcDescriptorRangeStart.ptr, NumDescriptors, hook.mCbvDescriptorSize
            );
        } else if (DescriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && hook.mRtvDescriptorSize > 0u) {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            for (UINT i = 0u; i < NumDescriptors; ++i) {
                const SIZE_T srcPtr = SrcDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * hook.mRtvDescriptorSize;
                const SIZE_T dstPtr = DestDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * hook.mRtvDescriptorSize;
                auto it = hook.mRtvToResource.find(srcPtr);
                if (it != hook.mRtvToResource.end()) {
                    hook.mRtvToResource[dstPtr] = it->second;
                    RenderDragonDumper::Instance().TrackRTV(D3D12_CPU_DESCRIPTOR_HANDLE{ dstPtr }, it->second, DXGI_FORMAT_UNKNOWN);
                }
            }
        } else if (DescriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_DSV && hook.mDsvDescriptorSize > 0u) {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            for (UINT i = 0u; i < NumDescriptors; ++i) {
                const SIZE_T srcPtr = SrcDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * hook.mDsvDescriptorSize;
                const SIZE_T dstPtr = DestDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * hook.mDsvDescriptorSize;
                auto it = hook.mDsvToResource.find(srcPtr);
                if (it != hook.mDsvToResource.end()) {
                    hook.mDsvToResource[dstPtr] = it->second;
                    RenderDragonDumper::Instance().TrackDSV(D3D12_CPU_DESCRIPTOR_HANDLE{ dstPtr }, it->second, DXGI_FORMAT_UNKNOWN);
                }
            }
        }
    }
    hook.mOrigCopyDescriptorsSimple(self, NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType);
}

namespace {
struct CachedHeapMeta {
    ID3D12DescriptorHeap*       heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE  type = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
    UINT                        numDescriptors = 0u;
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
};

const CachedHeapMeta& LookupHeapMetaFast(ID3D12DescriptorHeap* heap) noexcept {
    static thread_local CachedHeapMeta tl_Cache[8]{};
    static thread_local uint32_t       tl_Cursor = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (tl_Cache[i].heap == heap) return tl_Cache[i];
    }
    CachedHeapMeta m{};
    m.heap = heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd = heap->GetDesc();
    m.type           = hd.Type;
    m.numDescriptors = hd.NumDescriptors;
    if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0u) {
        m.gpuStart = heap->GetGPUDescriptorHandleForHeapStart();
        m.cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
    }
    const uint32_t slot = (tl_Cursor++) & 7u;
    tl_Cache[slot] = m;
    return tl_Cache[slot];
}
} // namespace

void STDMETHODCALLTYPE D3D12Runtime::HookIASetIndexBuffer(
    ID3D12GraphicsCommandList*     self,
    const D3D12_INDEX_BUFFER_VIEW* pView
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        auto& st = hook.GetCmdListStateFast(self);
        if (pView != nullptr && pView->BufferLocation != 0ull) {
            st.ibView  = *pView;
            st.ibValid = true;
        } else {
            st.ibValid = false;
        }
    }
    hook.mOrigIASetIndexBuffer(self, pView);
}

void STDMETHODCALLTYPE D3D12Runtime::HookIASetVertexBuffers(
    ID3D12GraphicsCommandList*      self,
    UINT                            StartSlot,
    UINT                            NumViews,
    const D3D12_VERTEX_BUFFER_VIEW* pViews
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0 && pViews != nullptr) {
        auto& st = hook.GetCmdListStateFast(self);
        for (UINT i = 0u; i < NumViews; ++i) {
            const UINT slot = StartSlot + i;
            if (slot < 8u) {
                st.vbViews[slot] = pViews[i];
                if (pViews[i].BufferLocation != 0ull && pViews[i].StrideInBytes > 0u) {
                    st.vbValidMask |= (1u << slot);
                } else {
                    st.vbValidMask &= ~(1u << slot);
                }
            }
        }
    }
    hook.mOrigIASetVertexBuffers(self, StartSlot, NumViews, pViews);
}

void STDMETHODCALLTYPE D3D12Runtime::HookDrawInstanced(
    ID3D12GraphicsCommandList* self,
    UINT                       VertexCountPerInstance,
    UINT                       InstanceCount,
    UINT                       StartVertexLocation,
    UINT                       StartInstanceLocation
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        const bool skip = RenderDragonFrontend::Instance().ShouldSkipDraw(self);
        if (RenderDragonDumper::Instance().IsRecording()) RenderDragonDumper::Instance().RecordDraw(self, skip);
        if (skip) return;
        if (RenderDragonFrontend::Instance().IsCommandListSelectionOutline(self)) { static std::atomic<uint32_t> sSelN{0u}; if (sSelN.fetch_add(1u, std::memory_order_relaxed) < 4u) { char b[160]{}; std::snprintf(b, sizeof(b), "[RD_SEL_DRAW] indexed=0 cnt=%u inst=%u cmd=%p", VertexCountPerInstance, InstanceCount, static_cast<void*>(self)); D3D12Runtime::LogInfoLine(b); } }
        if (!core::IsBypassToVibrantVisuals() &&
            RenderDragonFrontend::Instance().IsCommandListSimpleWeatherOnScene(self) &&
            SimpleGBufferFrontend::Instance().IsEnabled() &&
            SimpleGBufferFrontend::Instance().HasTranslucentTargets() &&
            RenderDragonFrontend::Instance().SkipSimpleTerrainChunks()) {
            if (const auto* stPtr = hook.FindCmdListStateFast(self); stPtr != nullptr && stPtr->graphicsRootSig != nullptr) {
                if (auto* wPso = RenderDragonFrontend::Instance().ResolveSimpleWeatherPso(stPtr->pipelineState)) {
                    CapturedWeatherDraw wd{};
                    wd.companionPso = wPso;
                    wd.rootSig      = stPtr->graphicsRootSig;
                    wd.heapCount    = std::min<uint32_t>(stPtr->descriptorHeapCount, 2u);
                    for (uint32_t hi = 0u; hi < wd.heapCount; ++hi) wd.heaps[hi] = stPtr->descriptorHeaps[hi];
                    std::memcpy(wd.rootCbvs, stPtr->rootCbvs, sizeof(wd.rootCbvs));
                    std::memcpy(wd.rootTables, stPtr->rootTables, sizeof(wd.rootTables));
                    std::memcpy(wd.vbViews, stPtr->vbViews, sizeof(wd.vbViews));
                    wd.vbValidMask  = stPtr->vbValidMask;
                    wd.isIndexed    = false;
                    wd.countPerInst = VertexCountPerInstance;
                    wd.instCount    = InstanceCount;
                    wd.startIdxOrV  = StartVertexLocation;
                    wd.startInst    = StartInstanceLocation;
                    SimpleGBufferFrontend::Instance().CaptureWeatherDraw(self, wd);
                    return;
                }
            }
        }
        const bool isSimpleActor = RenderDragonFrontend::Instance().IsCommandListSimpleActorOnScene(self);
        if (!core::IsBypassToVibrantVisuals() && VertexCountPerInstance <= 30000u && InstanceCount > 0u && InstanceCount <= 512u &&
            (RenderDragonFrontend::Instance().IsCommandListActorPrepassOnOpaque(self) || isSimpleActor)) {
            if (const auto* stPtr = hook.FindCmdListStateFast(self)) {
                const auto& st = *stPtr;
                dxr::ActorPsoLayout layout{};
                if (dxr::ActorGeometryCapture::Instance().LookupActorPsoLayout(st.pipelineState, layout) &&
                    layout.posSlot < 8u && ((st.vbValidMask & (1u << layout.posSlot)) != 0u)) {
                    const UINT vbStride = st.vbViews[layout.posSlot].StrideInBytes;
                    if (vbStride >= 24u && vbStride <= 128u) {
                        dxr::CapturedActorDraw draw{};
                        draw.layout            = layout;
                        draw.isIndexed         = false;
                        draw.isSimpleMode      = isSimpleActor;
                        draw.indexCountPerInst = VertexCountPerInstance;
                        draw.instanceCount     = InstanceCount;
                        draw.startIndex        = StartVertexLocation;
                        draw.startInstance     = StartInstanceLocation;
                        draw.vbGpuVa           = st.vbViews[layout.posSlot].BufferLocation;
                        draw.vbStride          = vbStride;
                        draw.vbSizeBytes       = st.vbViews[layout.posSlot].SizeInBytes;
                        if (layout.isInstanced && layout.instSlot < 8u && ((st.vbValidMask & (1u << layout.instSlot)) != 0u)) {
                            draw.instVbGpuVa     = st.vbViews[layout.instSlot].BufferLocation;
                            draw.instVbStride    = st.vbViews[layout.instSlot].StrideInBytes;
                            draw.instVbSizeBytes = st.vbViews[layout.instSlot].SizeInBytes;
                        }
                        for (UINT rp = 0u; rp < 16u; ++rp) {
                            if (st.rootCbvs[rp] != 0ull) {
                                if (draw.cb0GpuVa == 0ull) {
                                    draw.cb0GpuVa = st.rootCbvs[rp];
                                } else if (draw.cb1GpuVa == 0ull && st.rootCbvs[rp] != draw.cb0GpuVa) {
                                    draw.cb1GpuVa = st.rootCbvs[rp];
                                    break;
                                }
                            }
                        }
                        if (st.cbvSrvUavHeap != nullptr && hook.mCbvDescriptorSize > 0u) {
                            const auto& hm = LookupHeapMetaFast(st.cbvSrvUavHeap);
                            const UINT64 heapSpanBytes = static_cast<UINT64>(hm.numDescriptors) * static_cast<UINT64>(hook.mCbvDescriptorSize);
                            if (draw.cb0GpuVa == 0ull || (isSimpleActor && draw.cb1GpuVa == 0ull)) {
                                for (UINT rp = 0u; rp < 16u; ++rp) {
                                    if (st.rootTables[rp].ptr < hm.gpuStart.ptr) continue;
                                    const UINT64 byteOff = st.rootTables[rp].ptr - hm.gpuStart.ptr;
                                    if (byteOff >= heapSpanBytes) continue;
                                    const SIZE_T baseCpu = hm.cpuStart.ptr + static_cast<SIZE_T>(byteOff);
                                    for (UINT cSlot = 0u; cSlot < 2u; ++cSlot) {
                                        if (byteOff + static_cast<UINT64>(cSlot) * hook.mCbvDescriptorSize >= heapSpanBytes) break;
                                        const D3D12_GPU_VIRTUAL_ADDRESS va = dxr::ActorGeometryCapture::Instance().LookupCbvDescriptor(
                                            baseCpu + static_cast<SIZE_T>(cSlot) * hook.mCbvDescriptorSize);
                                        if (va == 0ull) continue;
                                        if (draw.cb0GpuVa == 0ull) {
                                            draw.cb0GpuVa = va;
                                            draw.cbvFromTable = true;
                                        } else if (draw.cb1GpuVa == 0ull && va != draw.cb0GpuVa) {
                                            draw.cb1GpuVa = va;
                                            break;
                                        }
                                    }
                                    if (draw.cb0GpuVa != 0ull && (!isSimpleActor || draw.cb1GpuVa != 0ull)) break;
                                }
                            }
                            if (isSimpleActor) {
                                auto& atlasCap = terrain::TerrainAtlasCapture::Instance();
                                uint64_t bestTexScore = 0ull;
                                SIZE_T   bestBaseCpu  = 0u;
                                UINT64   bestByteOff  = 0ull;
                                for (UINT rp = 0u; rp < 16u; ++rp) {
                                    if (st.rootTables[rp].ptr < hm.gpuStart.ptr) continue;
                                    const UINT64 byteOff = st.rootTables[rp].ptr - hm.gpuStart.ptr;
                                    if (byteOff >= heapSpanBytes) continue;
                                    const SIZE_T baseCpu = hm.cpuStart.ptr + static_cast<SIZE_T>(byteOff);
                                    for (UINT slotOff = 0u; slotOff < 4u; ++slotOff) {
                                        const UINT64 sOff = byteOff + static_cast<UINT64>(slotOff) * hook.mCbvDescriptorSize;
                                        if (sOff >= heapSpanBytes) continue;
                                        terrain::TerrainAtlasCapture::SrvTexMeta meta{};
                                        if (!atlasCap.LookupSrvDescriptorMeta(baseCpu + static_cast<SIZE_T>(slotOff) * hook.mCbvDescriptorSize, meta) ||
                                            meta.resource == nullptr || meta.isRtDsvUav || meta.width < 8u || meta.height < 8u) continue;
                                        const bool isTiny16 = (meta.width == 16u && meta.height == 16u);
                                        const uint64_t score = (static_cast<uint64_t>(meta.width) * meta.height) +
                                                               ((slotOff == 0u) ? (1ull << 40) : 0ull) +
                                                               (isTiny16 ? 0ull : (1ull << 38));
                                        if (score > bestTexScore) {
                                            bestTexScore         = score;
                                            bestBaseCpu          = baseCpu;
                                            bestByteOff          = byteOff;
                                            draw.albedoTex       = meta.resource;
                                            draw.albedoFmt       = meta.format;
                                            draw.albedoWidth     = meta.width;
                                            draw.albedoHeight    = meta.height;
                                            draw.albedoMipLevels = meta.mipLevels;
                                        }
                                    }
                                }
                                if ((layout.actorMatKind == 2u || layout.actorMatKind == 3u) &&
                                    bestBaseCpu != 0u && bestByteOff + hook.mCbvDescriptorSize < heapSpanBytes) {
                                    terrain::TerrainAtlasCapture::SrvTexMeta meta1{};
                                    if (atlasCap.LookupSrvDescriptorMeta(bestBaseCpu + hook.mCbvDescriptorSize, meta1) &&
                                        meta1.resource != nullptr && !meta1.isRtDsvUav && meta1.resource != draw.albedoTex.Get()) {
                                        draw.secondaryTex       = meta1.resource;
                                        draw.secondaryFmt       = meta1.format;
                                        draw.secondaryMipLevels = meta1.mipLevels;
                                    }
                                }
                            }
                        }
                        if (draw.cb0GpuVa != 0ull) {
                            const bool captured = dxr::ActorGeometryCapture::Instance().CaptureDraw(self, draw);
                            if (captured && isSimpleActor && draw.layout.allowUnifiedGbuf && draw.albedoTex != nullptr &&
                                SimpleGBufferFrontend::Instance().IsEnabled() &&
                                SimpleGBufferFrontend::Instance().HasActorGbufPipeline() &&
                                RenderDragonFrontend::Instance().SkipSimpleTerrainChunks()) {
                                return; // Track 2 Phase B: rasterized directly into unified Simple Actor G-Buffer!
                            }
                        }
                    }
                }
            }
        }
    }
    hook.mOrigDrawInstanced(self, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE D3D12Runtime::HookDrawIndexedInstanced(
    ID3D12GraphicsCommandList* self,
    UINT                       IndexCountPerInstance,
    UINT                       InstanceCount,
    UINT                       StartIndexLocation,
    INT                        BaseVertexLocation,
    UINT                       StartInstanceLocation
) {
    auto& hook = Instance();
    const bool profDraw = (g_InternalCallDepth == 0) && (core::FrameTelemetry::Instance().IsBenchCapturing() || overlay::ImGuiOverlay::Instance().IsVisible());
    LARGE_INTEGER hd0{}, hd1{};
    if (profDraw) QueryPerformanceCounter(&hd0);
    if (g_InternalCallDepth == 0) {
        if (!terrain::TerrainAtlasCapture::Instance().HasConfirmedAlbedo() &&
            RenderDragonFrontend::Instance().IsCommandListSimpleTerrainChunk(self)) {
            if (const auto* stPtr = hook.FindCmdListStateFast(self);
                stPtr != nullptr && stPtr->cbvSrvUavHeap != nullptr && hook.mCbvDescriptorSize > 0u) {
                const auto& hm = LookupHeapMetaFast(stPtr->cbvSrvUavHeap);
                const UINT64 heapSpanBytes = static_cast<UINT64>(hm.numDescriptors) * static_cast<UINT64>(hook.mCbvDescriptorSize);
                // Verified RenderChunk.material.bin PS bindings: t0=s_LightMapTexture, t1=s_MatTexture (atlas.terrain), t2=s_SeasonsTexture
                // Use cached SrvTexMeta (zero GetDesc on adjacent heap slots), prefer exact t1 (slot 1) & highest area, and log candidates.
                auto& atlasCap = terrain::TerrainAtlasCapture::Instance();
                ID3D12Resource* bestTex   = nullptr;
                uint64_t        bestScore = 0ull;
                char            scanBuf[384]{};
                int             scanLen   = 0;
                for (UINT rp = 0u; rp < 16u; ++rp) {
                    if (stPtr->rootTables[rp].ptr < hm.gpuStart.ptr) continue;
                    const UINT64 byteOff = stPtr->rootTables[rp].ptr - hm.gpuStart.ptr;
                    if (byteOff >= heapSpanBytes) continue;
                    const SIZE_T baseCpu = hm.cpuStart.ptr + static_cast<SIZE_T>(byteOff);
                    for (UINT slotOff = 0u; slotOff < 8u; ++slotOff) {
                        const UINT64 slotByteOff = byteOff + static_cast<UINT64>(slotOff) * hook.mCbvDescriptorSize;
                        if (slotByteOff >= heapSpanBytes) continue;
                        const SIZE_T sCpu = baseCpu + static_cast<SIZE_T>(slotOff) * hook.mCbvDescriptorSize;
                        terrain::TerrainAtlasCapture::SrvTexMeta meta{};
                        if (!atlasCap.LookupSrvDescriptorMeta(sCpu, meta) || meta.resource == nullptr) continue;
                        if (scanLen < static_cast<int>(sizeof(scanBuf)) - 64) {
                            scanLen += std::snprintf(scanBuf + scanLen, sizeof(scanBuf) - scanLen,
                                " [rp=%u s=%u %ux%u m=%u f=%u bad=%u seq=%llu]", rp, slotOff, meta.width, meta.height,
                                static_cast<unsigned>(meta.mipLevels), static_cast<unsigned>(meta.format),
                                meta.isRtDsvUav ? 1u : 0u, static_cast<unsigned long long>(meta.seenSeq));
                        }
                        if (meta.isRtDsvUav || meta.width < 512u || meta.height < 256u) continue;
                        const uint64_t score = (static_cast<uint64_t>(meta.width) * meta.height) +
                                               ((meta.width >= 1024u && meta.height >= 512u) ? (1ull << 42) : 0ull) +
                                               ((slotOff == 1u) ? (1ull << 40) : 0ull) +
                                               ((meta.mipLevels > 1u) ? (1ull << 38) : 0ull);
                        if (score > bestScore) {
                            bestScore = score;
                            bestTex   = meta.resource;
                        }
                    }
                }
                if (bestTex != nullptr) {
                    atlasCap.ConfirmBoundTerrainAtlases(bestTex, nullptr, nullptr);
                    if (atlasCap.HasConfirmedAlbedo()) {
                        char lbuf[448]{};
                        std::snprintf(lbuf, sizeof(lbuf), "[TERRAIN_ATLAS_SCAN] latched=%p candidates:%s", static_cast<void*>(bestTex), scanBuf);
                        D3D12Runtime::LogInfoLine(lbuf);
                    }
                } else {
                    static std::atomic<uint32_t> sMissLogs{ 0u };
                    if (sMissLogs.fetch_add(1u, std::memory_order_relaxed) < 3u) {
                        char lbuf[448]{};
                        std::snprintf(lbuf, sizeof(lbuf), "[TERRAIN_ATLAS_MISS] tracked=%u candidates:%s", atlasCap.TrackedCandidateCount(), scanBuf[0] ? scanBuf : " <none>");
                        D3D12Runtime::LogInfoLine(lbuf);
                    }
                }
            }
        }
        const bool skip = RenderDragonFrontend::Instance().ShouldSkipDraw(self);
        if (RenderDragonDumper::Instance().IsRecording()) RenderDragonDumper::Instance().RecordDraw(self, skip);
        if (skip) {
            if (profDraw) { QueryPerformanceCounter(&hd1); core::FrameTelemetry::Instance().AddCpuHookQpcTicks(hd1.QuadPart - hd0.QuadPart); }
            return;
        }
        if (RenderDragonFrontend::Instance().IsCommandListSelectionOutline(self)) { static std::atomic<uint32_t> sSelI{0u}; if (sSelI.fetch_add(1u, std::memory_order_relaxed) < 4u) { char b[160]{}; std::snprintf(b, sizeof(b), "[RD_SEL_DRAW] indexed=1 cnt=%u inst=%u cmd=%p", IndexCountPerInstance, InstanceCount, static_cast<void*>(self)); D3D12Runtime::LogInfoLine(b); } }
        if (!core::IsBypassToVibrantVisuals() &&
            RenderDragonFrontend::Instance().IsCommandListSimpleWeatherOnScene(self) &&
            SimpleGBufferFrontend::Instance().IsEnabled() &&
            SimpleGBufferFrontend::Instance().HasTranslucentTargets() &&
            RenderDragonFrontend::Instance().SkipSimpleTerrainChunks()) {
            if (const auto* stPtr = hook.FindCmdListStateFast(self); stPtr != nullptr && stPtr->ibValid && stPtr->graphicsRootSig != nullptr) {
                if (auto* wPso = RenderDragonFrontend::Instance().ResolveSimpleWeatherPso(stPtr->pipelineState)) {
                    CapturedWeatherDraw wd{};
                    wd.companionPso = wPso;
                    wd.rootSig      = stPtr->graphicsRootSig;
                    wd.heapCount    = std::min<uint32_t>(stPtr->descriptorHeapCount, 2u);
                    for (uint32_t hi = 0u; hi < wd.heapCount; ++hi) wd.heaps[hi] = stPtr->descriptorHeaps[hi];
                    std::memcpy(wd.rootCbvs, stPtr->rootCbvs, sizeof(wd.rootCbvs));
                    std::memcpy(wd.rootTables, stPtr->rootTables, sizeof(wd.rootTables));
                    std::memcpy(wd.vbViews, stPtr->vbViews, sizeof(wd.vbViews));
                    wd.vbValidMask  = stPtr->vbValidMask;
                    wd.ibView       = stPtr->ibView;
                    wd.isIndexed    = true;
                    wd.countPerInst = IndexCountPerInstance;
                    wd.instCount    = InstanceCount;
                    wd.startIdxOrV  = StartIndexLocation;
                    wd.baseVertex   = BaseVertexLocation;
                    wd.startInst    = StartInstanceLocation;
                    SimpleGBufferFrontend::Instance().CaptureWeatherDraw(self, wd);
                    if (profDraw) { QueryPerformanceCounter(&hd1); core::FrameTelemetry::Instance().AddCpuHookQpcTicks(hd1.QuadPart - hd0.QuadPart); }
                    return;
                }
            }
        }
        const bool isSimpleActor = RenderDragonFrontend::Instance().IsCommandListSimpleActorOnScene(self);
        if (!core::IsBypassToVibrantVisuals() && IndexCountPerInstance <= 30000u && InstanceCount > 0u && InstanceCount <= 512u &&
            (RenderDragonFrontend::Instance().IsCommandListActorPrepassOnOpaque(self) || isSimpleActor)) {
            if (const auto* stPtr = hook.FindCmdListStateFast(self)) {
                const auto& st = *stPtr;
                dxr::ActorPsoLayout layout{};
                if (st.ibValid && dxr::ActorGeometryCapture::Instance().LookupActorPsoLayout(st.pipelineState, layout) &&
                    layout.posSlot < 8u && ((st.vbValidMask & (1u << layout.posSlot)) != 0u)) {
                    const UINT vbStride = st.vbViews[layout.posSlot].StrideInBytes;
                    if (vbStride >= 24u && vbStride <= 128u) {
                        dxr::CapturedActorDraw draw{};
                        draw.layout            = layout;
                        draw.isIndexed         = true;
                        draw.isSimpleMode      = isSimpleActor;
                        draw.indexCountPerInst = IndexCountPerInstance;
                        draw.instanceCount     = InstanceCount;
                        draw.startIndex        = StartIndexLocation;
                        draw.baseVertex        = BaseVertexLocation;
                        draw.startInstance     = StartInstanceLocation;
                        draw.vbGpuVa           = st.vbViews[layout.posSlot].BufferLocation;
                        draw.vbStride          = vbStride;
                        draw.vbSizeBytes       = st.vbViews[layout.posSlot].SizeInBytes;
                        draw.ibGpuVa           = st.ibView.BufferLocation;
                        draw.ibSizeBytes       = st.ibView.SizeInBytes;
                        draw.is16BitIndex      = (st.ibView.Format == DXGI_FORMAT_R16_UINT);
                        if (layout.isInstanced && layout.instSlot < 8u && ((st.vbValidMask & (1u << layout.instSlot)) != 0u)) {
                            draw.instVbGpuVa     = st.vbViews[layout.instSlot].BufferLocation;
                            draw.instVbStride    = st.vbViews[layout.instSlot].StrideInBytes;
                            draw.instVbSizeBytes = st.vbViews[layout.instSlot].SizeInBytes;
                        }
                        for (UINT rp = 0u; rp < 16u; ++rp) {
                            if (st.rootCbvs[rp] != 0ull) {
                                if (draw.cb0GpuVa == 0ull) {
                                    draw.cb0GpuVa = st.rootCbvs[rp];
                                } else if (draw.cb1GpuVa == 0ull && st.rootCbvs[rp] != draw.cb0GpuVa) {
                                    draw.cb1GpuVa = st.rootCbvs[rp];
                                    break;
                                }
                            }
                        }
                        if (st.cbvSrvUavHeap != nullptr && hook.mCbvDescriptorSize > 0u) {
                            const auto& hm = LookupHeapMetaFast(st.cbvSrvUavHeap);
                            const UINT64 heapSpanBytes = static_cast<UINT64>(hm.numDescriptors) * static_cast<UINT64>(hook.mCbvDescriptorSize);
                            if (draw.cb0GpuVa == 0ull || (isSimpleActor && draw.cb1GpuVa == 0ull)) {
                                for (UINT rp = 0u; rp < 16u; ++rp) {
                                    if (st.rootTables[rp].ptr < hm.gpuStart.ptr) continue;
                                    const UINT64 byteOff = st.rootTables[rp].ptr - hm.gpuStart.ptr;
                                    if (byteOff >= heapSpanBytes) continue;
                                    const SIZE_T baseCpu = hm.cpuStart.ptr + static_cast<SIZE_T>(byteOff);
                                    for (UINT cSlot = 0u; cSlot < 2u; ++cSlot) {
                                        if (byteOff + static_cast<UINT64>(cSlot) * hook.mCbvDescriptorSize >= heapSpanBytes) break;
                                        const D3D12_GPU_VIRTUAL_ADDRESS va = dxr::ActorGeometryCapture::Instance().LookupCbvDescriptor(
                                            baseCpu + static_cast<SIZE_T>(cSlot) * hook.mCbvDescriptorSize);
                                        if (va == 0ull) continue;
                                        if (draw.cb0GpuVa == 0ull) {
                                            draw.cb0GpuVa = va;
                                            draw.cbvFromTable = true;
                                        } else if (draw.cb1GpuVa == 0ull && va != draw.cb0GpuVa) {
                                            draw.cb1GpuVa = va;
                                            break;
                                        }
                                    }
                                    if (draw.cb0GpuVa != 0ull && (!isSimpleActor || draw.cb1GpuVa != 0ull)) break;
                                }
                            }
                            if (isSimpleActor) {
                                auto& atlasCap = terrain::TerrainAtlasCapture::Instance();
                                uint64_t bestTexScore = 0ull;
                                SIZE_T   bestBaseCpu  = 0u;
                                UINT64   bestByteOff  = 0ull;
                                for (UINT rp = 0u; rp < 16u; ++rp) {
                                    if (st.rootTables[rp].ptr < hm.gpuStart.ptr) continue;
                                    const UINT64 byteOff = st.rootTables[rp].ptr - hm.gpuStart.ptr;
                                    if (byteOff >= heapSpanBytes) continue;
                                    const SIZE_T baseCpu = hm.cpuStart.ptr + static_cast<SIZE_T>(byteOff);
                                    for (UINT slotOff = 0u; slotOff < 4u; ++slotOff) {
                                        const UINT64 sOff = byteOff + static_cast<UINT64>(slotOff) * hook.mCbvDescriptorSize;
                                        if (sOff >= heapSpanBytes) continue;
                                        terrain::TerrainAtlasCapture::SrvTexMeta meta{};
                                        if (!atlasCap.LookupSrvDescriptorMeta(baseCpu + static_cast<SIZE_T>(slotOff) * hook.mCbvDescriptorSize, meta) ||
                                            meta.resource == nullptr || meta.isRtDsvUav || meta.width < 8u || meta.height < 8u) continue;
                                        const bool isTiny16 = (meta.width == 16u && meta.height == 16u);
                                        const uint64_t score = (static_cast<uint64_t>(meta.width) * meta.height) +
                                                               ((slotOff == 0u) ? (1ull << 40) : 0ull) +
                                                               (isTiny16 ? 0ull : (1ull << 38));
                                        if (score > bestTexScore) {
                                            bestTexScore         = score;
                                            bestBaseCpu          = baseCpu;
                                            bestByteOff          = byteOff;
                                            draw.albedoTex       = meta.resource;
                                            draw.albedoFmt       = meta.format;
                                            draw.albedoWidth     = meta.width;
                                            draw.albedoHeight    = meta.height;
                                            draw.albedoMipLevels = meta.mipLevels;
                                        }
                                    }
                                }
                                if ((layout.actorMatKind == 2u || layout.actorMatKind == 3u) &&
                                    bestBaseCpu != 0u && bestByteOff + hook.mCbvDescriptorSize < heapSpanBytes) {
                                    terrain::TerrainAtlasCapture::SrvTexMeta meta1{};
                                    if (atlasCap.LookupSrvDescriptorMeta(bestBaseCpu + hook.mCbvDescriptorSize, meta1) &&
                                        meta1.resource != nullptr && !meta1.isRtDsvUav && meta1.resource != draw.albedoTex.Get()) {
                                        draw.secondaryTex       = meta1.resource;
                                        draw.secondaryFmt       = meta1.format;
                                        draw.secondaryMipLevels = meta1.mipLevels;
                                    }
                                }
                            }
                        }
                        if (draw.cb0GpuVa != 0ull) {
                            const bool captured = dxr::ActorGeometryCapture::Instance().CaptureDraw(self, draw);
                            if (captured && isSimpleActor && draw.layout.allowUnifiedGbuf && draw.albedoTex != nullptr &&
                                SimpleGBufferFrontend::Instance().IsEnabled() &&
                                SimpleGBufferFrontend::Instance().HasActorGbufPipeline() &&
                                RenderDragonFrontend::Instance().SkipSimpleTerrainChunks()) {
                                if (profDraw) { QueryPerformanceCounter(&hd1); core::FrameTelemetry::Instance().AddCpuHookQpcTicks(hd1.QuadPart - hd0.QuadPart); }
                                return; // Track 2 Phase B: rasterized directly into unified Simple Actor G-Buffer!
                            }
                        }
                    }
                }
            }
        }
    }
    if (profDraw) { QueryPerformanceCounter(&hd1); core::FrameTelemetry::Instance().AddCpuHookQpcTicks(hd1.QuadPart - hd0.QuadPart); }
    hook.mOrigDrawIndexedInstanced(self, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE D3D12Runtime::HookDispatch(
    ID3D12GraphicsCommandList* self,
    UINT                       ThreadGroupCountX,
    UINT                       ThreadGroupCountY,
    UINT                       ThreadGroupCountZ
) {
    auto& hook = Instance();
    ID3D12PipelineState* swapOrigPso = nullptr;
    ID3D12PipelineState* swapNeutPso = nullptr;
    if (g_InternalCallDepth == 0) {
        if (RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            RenderDragonFrontend::Instance().OnDispatch(self);
            if (RenderDragonFrontend::Instance().ShouldSkipDispatch(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ)) {
                return;
            }
            swapNeutPso = RenderDragonFrontend::Instance().ResolveNeutralPsoForDispatch(self, &swapOrigPso);
        }
        if (RenderDragonDumper::Instance().IsRecording()) {
            RenderDragonDumper::Instance().RecordDispatch(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
        }
    }
    if (swapNeutPso != nullptr) {
        hook.mOrigSetPipelineState(self, swapNeutPso);
        hook.mOrigDispatch(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
        if (swapOrigPso != nullptr) {
            hook.mOrigSetPipelineState(self, swapOrigPso);
        }
        return;
    }
    hook.mOrigDispatch(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
}

void STDMETHODCALLTYPE D3D12Runtime::HookSetDescriptorHeaps(
    ID3D12GraphicsCommandList*   self,
    UINT                         NumDescriptorHeaps,
    ID3D12DescriptorHeap* const* ppDescriptorHeaps
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        auto& state = hook.GetCmdListStateFast(self);
        state.descriptorHeapCount = 0u;
        state.cbvSrvUavHeap = nullptr;
        if (ppDescriptorHeaps != nullptr && NumDescriptorHeaps > 0u) {
            const UINT nCopy = (NumDescriptorHeaps <= 2u) ? NumDescriptorHeaps : 2u;
            for (UINT hi = 0u; hi < nCopy; ++hi) state.descriptorHeaps[hi] = ppDescriptorHeaps[hi];
            state.descriptorHeapCount = nCopy;
            for (UINT i = 0u; i < NumDescriptorHeaps; ++i) {
                if (ppDescriptorHeaps[i] != nullptr &&
                    LookupHeapMetaFast(ppDescriptorHeaps[i]).type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    state.cbvSrvUavHeap = ppDescriptorHeaps[i];
                }
            }
        }
    }
    hook.mOrigSetDescriptorHeaps(self, NumDescriptorHeaps, ppDescriptorHeaps);
}

void STDMETHODCALLTYPE D3D12Runtime::HookSetGraphicsRootSignature(
    ID3D12GraphicsCommandList* self,
    ID3D12RootSignature*       pRootSignature
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        auto& st           = hook.GetCmdListStateFast(self);
        st.graphicsRootSig = pRootSignature;
        if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            st.graphicsRootTables.clear();
            st.graphicsRootCbvs.clear();
        }
        std::memset(st.rootCbvs, 0, sizeof(st.rootCbvs));
        std::memset(st.rootTables, 0, sizeof(st.rootTables));
    }
    hook.mOrigSetGraphicsRootSignature(self, pRootSignature);
}

void STDMETHODCALLTYPE D3D12Runtime::HookSetGraphicsRootDescriptorTable(
    ID3D12GraphicsCommandList*  self,
    UINT                        RootParameterIndex,
    D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        auto& st = hook.GetCmdListStateFast(self);
        if (RootParameterIndex < 16u) {
            st.rootTables[RootParameterIndex] = BaseDescriptor;
            st.rootCbvs[RootParameterIndex]   = 0ull;
        }
        if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            st.graphicsRootTables[RootParameterIndex] = BaseDescriptor;
        }
    }
    hook.mOrigSetGraphicsRootDescriptorTable(self, RootParameterIndex, BaseDescriptor);
}

void STDMETHODCALLTYPE D3D12Runtime::HookSetGraphicsRootConstantBufferView(
    ID3D12GraphicsCommandList* self,
    UINT                       RootParameterIndex,
    D3D12_GPU_VIRTUAL_ADDRESS  BufferLocation
) {
    auto& hook = Instance();
    if (g_InternalCallDepth == 0) {
        auto& st = hook.GetCmdListStateFast(self);
        if (RootParameterIndex < 16u) {
            st.rootCbvs[RootParameterIndex]       = BufferLocation;
            st.rootTables[RootParameterIndex].ptr = 0ull;
        }
        if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            st.graphicsRootCbvs[RootParameterIndex] = BufferLocation;
        }
    }
    hook.mOrigSetGraphicsRootConstantBufferView(self, RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE D3D12Runtime::HookOMSetRenderTargets(
    ID3D12GraphicsCommandList*         self,
    UINT                               NumRenderTargetDescriptors,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pRenderTargetDescriptors,
    BOOL                               RTsSingleHandleToDescriptorRange,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pDepthStencilDescriptor
) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0) {
        hook.mOrigOMSetRenderTargets(
            self, NumRenderTargetDescriptors, pRenderTargetDescriptors,
            RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor
        );
        return;
    }

    const bool profOm = core::FrameTelemetry::Instance().IsBenchCapturing() || overlay::ImGuiOverlay::Instance().IsVisible();
    LARGE_INTEGER ho0{}, ho1{};
    if (profOm) QueryPerformanceCounter(&ho0);
    if (RenderDragonDumper::Instance().IsRecording()) {
        UINT rtvInc = hook.mRtvDescriptorSize;
        if (rtvInc == 0u && hook.mDevice != nullptr) {
            rtvInc = hook.mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }
        RenderDragonDumper::Instance().RecordOMSetRenderTargets(
            self, NumRenderTargetDescriptors, pRenderTargetDescriptors,
            RTsSingleHandleToDescriptorRange, rtvInc, pDepthStencilDescriptor
        );
    }
    if (RenderDragonFrontend::Instance().IsEnabled()) {
        ID3D12Resource* rts[8]{};
        ID3D12Resource* dsvRes          = nullptr;
        uint32_t        swapW           = 0u;
        uint32_t        swapH           = 0u;
        bool            firstIsBackbuf  = false;
        const UINT      nRtvs           = std::min<UINT>(NumRenderTargetDescriptors, 8u);
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            swapW = hook.mFrameRes.outputWidth;
            swapH = hook.mFrameRes.outputHeight;
            if (pRenderTargetDescriptors != nullptr) {
                for (UINT i = 0u; i < nRtvs; ++i) {
                    const D3D12_CPU_DESCRIPTOR_HANDLE h =
                        hook.ResolveRtvHandle(pRenderTargetDescriptors, i, RTsSingleHandleToDescriptorRange);
                    auto it = hook.mRtvToResource.find(h.ptr);
                    rts[i]  = (it != hook.mRtvToResource.end()) ? it->second : nullptr;
                }
                if (rts[0] != nullptr) {
                    firstIsBackbuf = IsSwapchainBuffer(hook.mSwapchainBackbuffers, rts[0]);
                }
            }
            if (pDepthStencilDescriptor != nullptr) {
                auto dit = hook.mDsvToResource.find(pDepthStencilDescriptor->ptr);
                dsvRes   = (dit != hook.mDsvToResource.end()) ? dit->second : nullptr;
            }
        }
        RenderDragonFrontend::Instance().OnOMSetRenderTargets(
            self, nRtvs, rts, dsvRes, swapW, swapH, firstIsBackbuf
        );
    }
    if (profOm) { QueryPerformanceCounter(&ho1); core::FrameTelemetry::Instance().AddCpuHookQpcTicks(ho1.QuadPart - ho0.QuadPart); }
    if (RenderDragonDumper::Instance().IsLegacyHookBypassed()) {
        hook.mOrigOMSetRenderTargets(
            self, NumRenderTargetDescriptors, pRenderTargetDescriptors,
            RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor
        );
        return;
    }

    bool             triggerPostGBuffer = false;
    ID3D12Resource*       copySrcD0          = nullptr;
    D3D12_RESOURCE_STATES copyD0State        = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    CommandListState savedState{};

    {
        std::lock_guard<std::mutex> lock(hook.mMutex);
        auto& clState = hook.GetCmdListStateFast(self);

        if (hook.mRtvDescriptorSize == 0u && hook.mDevice != nullptr) {
            hook.mRtvDescriptorSize = hook.mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }

        if (hook.mCalibCapturing && hook.mCalibLinesInFrame < 600u) {
            ++hook.mCalibLinesInFrame;
            char line[512]{};
            int  pos = std::snprintf(
                line, sizeof(line),
                "[OMSetRT] cmd=%p numRT=%u single=%d",
                static_cast<void*>(self),
                NumRenderTargetDescriptors,
                RTsSingleHandleToDescriptorRange ? 1 : 0
            );
            if (pRenderTargetDescriptors != nullptr) {
                const UINT logCount = std::min<UINT>(NumRenderTargetDescriptors, 8u);
                for (UINT i = 0; i < logCount && pos > 0 && static_cast<size_t>(pos) < sizeof(line) - 64u; ++i) {
                    const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle =
                        hook.ResolveRtvHandle(pRenderTargetDescriptors, i, RTsSingleHandleToDescriptorRange);
                    auto            it  = hook.mRtvToResource.find(rtvHandle.ptr);
                    ID3D12Resource* res = (it != hook.mRtvToResource.end()) ? it->second : nullptr;
                    if (res != nullptr) {
                        const D3D12_RESOURCE_DESC d = res->GetDesc();
                        auto stIt = hook.mTrackedResourceStates.find(res);
                        const unsigned st = (stIt != hook.mTrackedResourceStates.end()) ? static_cast<unsigned>(stIt->second) : 0xFFFFFFFFu;
                        const bool isBB = IsSwapchainBuffer(hook.mSwapchainBackbuffers, res);
                        pos += std::snprintf(
                            line + pos, sizeof(line) - static_cast<size_t>(pos),
                            " RT%u(%p %llux%u f=%u st=0x%X bb=%d)",
                            i, static_cast<void*>(res),
                            static_cast<unsigned long long>(d.Width), d.Height,
                            static_cast<unsigned>(d.Format), st, isBB ? 1 : 0
                        );
                    } else {
                        pos += std::snprintf(
                            line + pos, sizeof(line) - static_cast<size_t>(pos),
                            " RT%u(untracked ptr=0x%llX)",
                            i, static_cast<unsigned long long>(rtvHandle.ptr)
                        );
                    }
                }
            }
            if (pDepthStencilDescriptor != nullptr && pos > 0 && static_cast<size_t>(pos) < sizeof(line) - 48u) {
                auto            dit  = hook.mDsvToResource.find(pDepthStencilDescriptor->ptr);
                ID3D12Resource* dsvR = (dit != hook.mDsvToResource.end()) ? dit->second : nullptr;
                if (dsvR != nullptr) {
                    const D3D12_RESOURCE_DESC dd = dsvR->GetDesc();
                    auto stIt = hook.mTrackedResourceStates.find(dsvR);
                    const unsigned st = (stIt != hook.mTrackedResourceStates.end()) ? static_cast<unsigned>(stIt->second) : 0xFFFFFFFFu;
                    std::snprintf(
                        line + pos, sizeof(line) - static_cast<size_t>(pos),
                        " DSV(%p %llux%u f=%u st=0x%X)",
                        static_cast<void*>(dsvR),
                        static_cast<unsigned long long>(dd.Width), dd.Height,
                        static_cast<unsigned>(dd.Format), st
                    );
                } else {
                    std::snprintf(
                        line + pos, sizeof(line) - static_cast<size_t>(pos),
                        " DSV(untracked ptr=0x%llX)",
                        static_cast<unsigned long long>(pDepthStencilDescriptor->ptr)
                    );
                }
            }
            WriteCalibrationLine(line);
        }

        // Detect RenderDragon's multi-RT G-buffer pass (colortex1..4 + depthtex0) only while in-world
        if (hook.mCameraUpdated && NumRenderTargetDescriptors >= 4u && pRenderTargetDescriptors != nullptr) {
            const UINT count = std::min<UINT>(NumRenderTargetDescriptors, 8u);
            ID3D12Resource* rts[8]{};
            for (UINT i = 0; i < count; ++i) {
                const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle =
                    hook.ResolveRtvHandle(pRenderTargetDescriptors, i, RTsSingleHandleToDescriptorRange);
                auto it = hook.mRtvToResource.find(rtvHandle.ptr);
                rts[i] = (it != hook.mRtvToResource.end()) ? it->second : nullptr;
            }

            bool matchedExact = false;
            if (NumRenderTargetDescriptors == 4u && rts[0] && rts[1] && rts[2] && rts[3]) {
                const D3D12_RESOURCE_DESC d0 = rts[0]->GetDesc();
                const D3D12_RESOURCE_DESC d1 = rts[1]->GetDesc();
                const D3D12_RESOURCE_DESC d2 = rts[2]->GetDesc();
                const D3D12_RESOURCE_DESC d3 = rts[3]->GetDesc();
                if (d0.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                    d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                    d2.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                    d3.Format == DXGI_FORMAT_R16G16_FLOAT) {
                    matchedExact                = true;
                    hook.mFrameRes.colortex1    = rts[0];
                    hook.mFrameRes.colortex2    = rts[1];
                    hook.mFrameRes.colortex3    = rts[2];
                    hook.mFrameRes.colortex4    = rts[3];
                    hook.mFrameRes.renderWidth  = static_cast<uint32_t>(d0.Width);
                    hook.mFrameRes.renderHeight = d0.Height;

                    // Reconcile colortex0 and colortex5 from RGBA16F ping-pong pairs ([c0_m, c0_a, c3_m, c3_a, c5_m, c5_a])
                    size_t c3Idx = hook.mHdrRgba16fTargets.size();
                    for (size_t k = 0; k < hook.mHdrRgba16fTargets.size(); ++k) {
                        if (hook.mHdrRgba16fTargets[k] == hook.mFrameRes.colortex3) {
                            c3Idx = k;
                            break;
                        }
                    }

                    ID3D12Resource* c0Cand = nullptr;
                    ID3D12Resource* c5Cand = nullptr;
                    for (size_t k = 0; k < hook.mHdrRgba16fTargets.size(); ++k) {
                        ID3D12Resource* cand = hook.mHdrRgba16fTargets[k];
                        if (cand == nullptr || cand == hook.mFrameRes.colortex3) {
                            continue;
                        }
                        if (c3Idx < hook.mHdrRgba16fTargets.size() && k >= c3Idx) {
                            continue;
                        }
                        const D3D12_RESOURCE_DESC cd = cand->GetDesc();
                        if (cd.Width >= 640ull && cd.Height >= 360u && cd.Width != cd.Height &&
                            static_cast<uint32_t>(cd.Width) == hook.mFrameRes.renderWidth &&
                            cd.Height == hook.mFrameRes.renderHeight) {
                            c0Cand = cand;
                            break;
                        }
                    }
                    if (c0Cand == nullptr) {
                        for (ID3D12Resource* cand : hook.mHdrRgba16fTargets) {
                            if (cand == nullptr || cand == hook.mFrameRes.colortex3) {
                                continue;
                            }
                            const D3D12_RESOURCE_DESC cd = cand->GetDesc();
                            if (static_cast<uint32_t>(cd.Width) == hook.mFrameRes.renderWidth &&
                                cd.Height == hook.mFrameRes.renderHeight) {
                                c0Cand = cand;
                                break;
                            }
                        }
                    }

                    if (c3Idx < hook.mHdrRgba16fTargets.size() && c3Idx + 2u < hook.mHdrRgba16fTargets.size()) {
                        ID3D12Resource* mainC5 = hook.mHdrRgba16fTargets[c3Idx + 2u];
                        if (mainC5 != nullptr && mainC5 != hook.mFrameRes.colortex3 && mainC5 != c0Cand) {
                            const D3D12_RESOURCE_DESC cd = mainC5->GetDesc();
                            if (hook.mFrameRes.outputWidth == 0u ||
                                (static_cast<uint32_t>(cd.Width) == hook.mFrameRes.outputWidth &&
                                 cd.Height == hook.mFrameRes.outputHeight)) {
                                c5Cand = mainC5;
                            }
                        }
                    }
                    if (c5Cand == nullptr) {
                        for (size_t k = 0; k < hook.mHdrRgba16fTargets.size(); ++k) {
                            if (c3Idx < hook.mHdrRgba16fTargets.size() && (k <= c3Idx || k == c3Idx + 1u)) {
                                continue;
                            }
                            ID3D12Resource* cand = hook.mHdrRgba16fTargets[k];
                            if (cand == nullptr || cand == hook.mFrameRes.colortex3 || cand == c0Cand) {
                                continue;
                            }
                            const D3D12_RESOURCE_DESC cd = cand->GetDesc();
                            if (hook.mFrameRes.outputWidth == 0u ||
                                (static_cast<uint32_t>(cd.Width) == hook.mFrameRes.outputWidth &&
                                 cd.Height == hook.mFrameRes.outputHeight)) {
                                c5Cand = cand;
                                break;
                            }
                        }
                    }
                    if (c0Cand != nullptr) {
                        hook.mFrameRes.colortex0 = c0Cand;
                    }
                    if (c5Cand != nullptr) {
                        hook.mFrameRes.colortex5 = c5Cand;
                    }
                }
            }

            if (matchedExact) {
                if (pDepthStencilDescriptor != nullptr) {
                    auto dit = hook.mDsvToResource.find(pDepthStencilDescriptor->ptr);
                    if (dit != hook.mDsvToResource.end() && dit->second != nullptr) {
                        hook.mFrameRes.depthtex0 = dit->second;
                    }
                }
                if (!hook.mGbufferSeenThisFrame) {
                    const size_t qBefore = g_PendingCamQueue.size();
                    if (!g_PendingCamQueue.empty()) {
                        const PendingCameraFrame f = g_PendingCamQueue.front();
                        g_PendingCamQueue.pop_front();
                        hook.mCamera.SetCurrentCamera(
                            f.view, f.proj, f.pos, f.nearP, f.farP, f.fov, f.aspect, f.depthInverted
                        );
                        if (g_CamPopLogCount < 12) {
                            ++g_CamPopLogCount;
                            char popBuf[192]{};
                            std::snprintf(
                                popBuf, sizeof(popBuf),
                                "[CAM_POP] tid=%lu qBefore=%zu pos=(%.3f,%.3f,%.3f)",
                                static_cast<unsigned long>(GetCurrentThreadId()),
                                qBefore, f.pos[0], f.pos[1], f.pos[2]
                            );
                            WriteCalibrationLine(popBuf);
                        }
                    }
                    g_LatchedGbufferCamera    = hook.mCamera;
                    g_HasLatchedGbufferCamera = true;
                }
                hook.mGbufferSeenThisFrame = true;
            }
        }
        // Detect gbuffers_water (colortex6, colortex7 RGBA8) and snapshot pre-water opaque depth
        else if (hook.mGbufferSeenThisFrame && !hook.mDlssEvaluatedThisFrame &&
                 NumRenderTargetDescriptors == 2u && pRenderTargetDescriptors != nullptr &&
                 pDepthStencilDescriptor != nullptr) {
            const D3D12_CPU_DESCRIPTOR_HANDLE h0 = hook.ResolveRtvHandle(pRenderTargetDescriptors, 0u, RTsSingleHandleToDescriptorRange);
            const D3D12_CPU_DESCRIPTOR_HANDLE h1 = hook.ResolveRtvHandle(pRenderTargetDescriptors, 1u, RTsSingleHandleToDescriptorRange);
            auto it0 = hook.mRtvToResource.find(h0.ptr);
            auto it1 = hook.mRtvToResource.find(h1.ptr);
            ID3D12Resource* r0 = (it0 != hook.mRtvToResource.end()) ? it0->second : nullptr;
            ID3D12Resource* r1 = (it1 != hook.mRtvToResource.end()) ? it1->second : nullptr;
            if (r0 && r1 && r0 != r1 && r0 != hook.mFrameRes.colortex1 && r0 != hook.mFrameRes.colortex2 && r1 != hook.mFrameRes.colortex1 && r1 != hook.mFrameRes.colortex2) {
                const D3D12_RESOURCE_DESC d0 = r0->GetDesc();
                const D3D12_RESOURCE_DESC d1 = r1->GetDesc();
                if (d0.Format == DXGI_FORMAT_R8G8B8A8_UNORM && d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                    static_cast<uint32_t>(d0.Width) == hook.mFrameRes.renderWidth && d0.Height == hook.mFrameRes.renderHeight &&
                    static_cast<uint32_t>(d1.Width) == hook.mFrameRes.renderWidth && d1.Height == hook.mFrameRes.renderHeight) {
                    hook.mFrameRes.colortex6 = r0;
                    hook.mFrameRes.colortex7 = r1;
                    if (!hook.mOpaqueDepthCopiedThisFrame) {
                        auto dit = hook.mDsvToResource.find(pDepthStencilDescriptor->ptr);
                        ID3D12Resource* srcD = (dit != hook.mDsvToResource.end() && dit->second != nullptr) ? dit->second : hook.mFrameRes.depthtex0;
                        if (srcD != nullptr) {
                            auto sit = hook.mTrackedResourceStates.find(srcD);
                            copyD0State = (sit != hook.mTrackedResourceStates.end()) ? sit->second : D3D12_RESOURCE_STATE_DEPTH_WRITE;
                            copySrcD0   = srcD;
                            hook.mOpaqueDepthCopiedThisFrame = true;
                        }
                    }
                }
            }
        }
        // Optional post-final.fsh timestamp bracket on subsequent RT switch of the same command list
        else if (hook.mDlssEvaluatedThisFrame && hook.mActiveTsFrameValid &&
                 self == hook.mActiveTsCmdList && !hook.mTsSlotHasFinal[hook.mActiveTsSlot] &&
                 hook.mTimestampHeap && hook.mTimestampReadback) {
            const uint32_t tsSlot = hook.mActiveTsSlot;
            const uint32_t qIdx   = tsSlot * kQueriesPerSlot + 13u;
            self->EndQuery(hook.mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qIdx);
            self->ResolveQueryData(
                hook.mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qIdx, 1u,
                hook.mTimestampReadback.Get(), static_cast<UINT64>(qIdx) * sizeof(uint64_t)
            );
            hook.mTsSlotHasFinal[tsSlot] = true;
        }
        // Detect transition from G-buffer pass -> final.fsh (single full-res non-colortex RT, no DSV)
        if (hook.mGbufferSeenThisFrame && !hook.mDlssEvaluatedThisFrame &&
            NumRenderTargetDescriptors == 1u && pRenderTargetDescriptors != nullptr &&
            pDepthStencilDescriptor == nullptr) {
            const D3D12_CPU_DESCRIPTOR_HANDLE rt0Handle =
                hook.ResolveRtvHandle(pRenderTargetDescriptors, 0u, RTsSingleHandleToDescriptorRange);
            auto it = hook.mRtvToResource.find(rt0Handle.ptr);
            ID3D12Resource* target = (it != hook.mRtvToResource.end()) ? it->second : nullptr;
            const bool isHdrColorTex =
                (target == hook.mFrameRes.colortex0 ||
                 target == hook.mFrameRes.colortex1 ||
                 target == hook.mFrameRes.colortex2 ||
                 target == hook.mFrameRes.colortex3 ||
                 target == hook.mFrameRes.colortex4 ||
                 target == hook.mFrameRes.colortex5 ||
                 target == hook.mFrameRes.colortex6 ||
                 target == hook.mFrameRes.colortex7);
            if (target != nullptr && !isHdrColorTex) {
                const D3D12_RESOURCE_DESC td = target->GetDesc();
                const bool isFullOutputTarget =
                    IsSwapchainBuffer(hook.mSwapchainBackbuffers, target) ||
                    (hook.mFrameRes.outputWidth > 0u &&
                     static_cast<uint32_t>(td.Width) == hook.mFrameRes.outputWidth &&
                     td.Height == hook.mFrameRes.outputHeight);
                if (isFullOutputTarget) {
                    if (hook.mLastRgba16fToSrv != nullptr &&
                        hook.mLastRgba16fToSrv != hook.mFrameRes.colortex3 &&
                        hook.mLastRgba16fToSrv != hook.mFrameRes.colortex0) {
                        const D3D12_RESOURCE_DESC ld = hook.mLastRgba16fToSrv->GetDesc();
                        if (hook.mFrameRes.outputWidth > 0u &&
                            static_cast<uint32_t>(ld.Width) == hook.mFrameRes.outputWidth &&
                            ld.Height == hook.mFrameRes.outputHeight &&
                            ld.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                            (ld.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                            hook.mFrameRes.colortex5 = hook.mLastRgba16fToSrv;
                        }
                    }
                    hook.mDlssEvaluatedThisFrame = true;
                    savedState                   = clState;
                    triggerPostGBuffer           = true;
                }
            }
        }
    }

    if (copySrcD0 != nullptr) {
        ScopedInternalGuard guard;
        if (hook.EnsureOpaqueDepthCopy(copySrcD0)) {
            D3D12_RESOURCE_BARRIER pre[2]{}; uint32_t pn = 0u;
            if (copyD0State != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                pre[pn].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; pre[pn].Transition.pResource = copySrcD0; pre[pn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; pre[pn].Transition.StateBefore = copyD0State; pre[pn].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE; ++pn;
            }
            if (hook.mOpaqueDepthState != D3D12_RESOURCE_STATE_COPY_DEST) {
                pre[pn].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; pre[pn].Transition.pResource = hook.mOpaqueDepthTex.Get(); pre[pn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; pre[pn].Transition.StateBefore = hook.mOpaqueDepthState; pre[pn].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST; ++pn;
            }
            if (pn > 0u) self->ResourceBarrier(pn, pre);
            self->CopyResource(hook.mOpaqueDepthTex.Get(), copySrcD0);
            D3D12_RESOURCE_BARRIER post[2]{}; uint32_t qn = 0u;
            if (copyD0State != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                post[qn].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; post[qn].Transition.pResource = copySrcD0; post[qn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; post[qn].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; post[qn].Transition.StateAfter = copyD0State; ++qn;
            }
            post[qn].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; post[qn].Transition.pResource = hook.mOpaqueDepthTex.Get(); post[qn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; post[qn].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; post[qn].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; ++qn;
            self->ResourceBarrier(qn, post);
            hook.mOpaqueDepthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
    }

    if (triggerPostGBuffer) {
        hook.ExecuteLightingAndDLSSRR(self);
        hook.RestoreCommandListState(self, savedState);
    }

    hook.mOrigOMSetRenderTargets(
        self, NumRenderTargetDescriptors, pRenderTargetDescriptors,
        RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor
    );
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookPresent(
    IDXGISwapChain* self,
    UINT            SyncInterval,
    UINT            Flags
) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0) {
        return hook.mOrigPresent(self, SyncInterval, Flags);
    }

    bool                needAttachStreamline = false;
    bool                needQueryOptimal     = false;
    uint32_t            optOutW              = 0u;
    uint32_t            optOutH              = 0u;
    DeviceReadyCallback readyCbToInvoke;
    ID3D12Device*       deviceForReadyCb     = nullptr;
    WorldResetCallback  worldResetCbToInvoke;
    bool                shouldCapture        = false;
    bool                shouldPoll           = false;
    double              presentMs            = 0.0;
    uint32_t            curFrameIdx          = 0u;
    DXGI_FORMAT         swapFmt              = DXGI_FORMAT_UNKNOWN;
    bool                tsReadyToRead        = false;
    uint32_t            tsReadSlot           = 0u;
    bool                tsHasFinal           = false;
    UINT64              tsFreq               = 0ull;
    ID3D12Resource*     tsRbRes              = nullptr;

    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);

    {
        std::lock_guard<std::mutex> lock(hook.mMutex);

        if (hook.mQpcFreq.QuadPart == 0) {
            QueryPerformanceFrequency(&hook.mQpcFreq);
        }
        if (hook.mHasPrevQpc && hook.mQpcFreq.QuadPart > 0) {
            presentMs =
                static_cast<double>(nowQpc.QuadPart - hook.mPrevPresentQpc.QuadPart) * 1000.0 /
                static_cast<double>(hook.mQpcFreq.QuadPart);
        }
        hook.mPrevPresentQpc = nowQpc;
        hook.mHasPrevQpc     = true;

        if (self != nullptr && static_cast<IDXGISwapChain*>(hook.mSwapChain.Get()) != self) {
            hook.mSwapChain.Reset();
            self->QueryInterface(IID_PPV_ARGS(hook.mSwapChain.ReleaseAndGetAddressOf()));
            hook.mSwapchainBackbuffers.clear();
        }
        if (hook.mDevice == nullptr && hook.mSwapChain != nullptr) {
            Microsoft::WRL::ComPtr<ID3D12Device> swapDev;
            if (SUCCEEDED(hook.mSwapChain->GetDevice(IID_PPV_ARGS(&swapDev)))) {
                hook.mDevice = swapDev.Get();
            }
        }

        if (hook.mSwapChain != nullptr) {
            DXGI_SWAP_CHAIN_DESC1 scDesc{};
            if (SUCCEEDED(hook.mSwapChain->GetDesc1(&scDesc))) {
                const bool sizeChanged = (hook.mLastSwapW != scDesc.Width ||
                                          hook.mLastSwapH != scDesc.Height);
                hook.mLastSwapW = scDesc.Width;
                hook.mLastSwapH = scDesc.Height;
                if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary() ||
                    hook.mFrameRes.outputWidth == 0u || hook.mFrameRes.outputHeight == 0u || sizeChanged) {
                    hook.mFrameRes.outputWidth  = scDesc.Width;
                    hook.mFrameRes.outputHeight = scDesc.Height;
                }
                swapFmt                     = scDesc.Format;

                if (sizeChanged || hook.mSwapchainBackbuffers.empty()) {
                    hook.mSwapchainBackbuffers.clear();
                    for (UINT i = 0; i < scDesc.BufferCount; ++i) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                        if (SUCCEEDED(hook.mSwapChain->GetBuffer(i, IID_PPV_ARGS(&bb)))) {
                            hook.mSwapchainBackbuffers.push_back(bb.Get());
                        }
                    }
                    hook.mResetDlssHistory         = true;
                    hook.mPendingResizeResetFrames = 6u;
                    hook.mResizeDiagLogFrames      = 10u;
                    hook.mResizeSkipLogFrames      = 30u;
                    SetResizeResetFramesRemaining(6u);
                    g_PendingCamQueue.clear();
                    g_RdNeedsCamDrain.store(true, std::memory_order_release);
                    hook.mCamera.InvalidateHistory();
                    if (sizeChanged) {
                        char rbBuf[160]{};
                        std::snprintf(rbBuf, sizeof(rbBuf), "[RESIZE_DIAG] Present sizeChanged out=%ux%u (reset=6)", scDesc.Width, scDesc.Height);
                        WriteCalibrationLine(rbBuf);
                    }
                }
            }
        }

        if (!hook.mDeviceAttached && hook.mDevice != nullptr && hook.mStreamline != nullptr) {
            hook.mDeviceAttached = true;
            needAttachStreamline = true;
            if (hook.mFrameRes.outputWidth > 0u && hook.mFrameRes.renderWidth == 0u) {
                needQueryOptimal = true;
                optOutW          = hook.mFrameRes.outputWidth;
                optOutH          = hook.mFrameRes.outputHeight;
            }
        }

        ++hook.mFrameIndex;
        curFrameIdx = hook.mFrameIndex;
        if (hook.mCameraUpdated) {
            ++hook.mFramesSinceCamera;
            ++hook.mFramesSinceCamPush;
            if (hook.mFramesSinceCamPush > 45u) {
                hook.mCameraUpdated     = false;
                hook.mFramesSinceCamera = 0u;
                hook.mResetDlssHistory  = true;
                hook.mPendingResizeResetFrames = 6u;
                hook.mCamera.InvalidateHistory();
                g_PendingCamQueue.clear();
                g_RdNeedsCamDrain.store(true, std::memory_order_release);
                g_HasLatchedGbufferCamera = false;
                // w64: DO NOT call PurgeTrackedResourceMapsLocked() on menu exit!
                // Bedrock reuses its RTV/DSV descriptor heaps and G-buffer textures on world reload.
                dxr::ActorGeometryCapture::Instance().ResetAllCaptures();
                worldResetCbToInvoke = hook.mWorldResetCb;
                hook.mLastCpuPreDxrMs  = 0.0;
                hook.mLastCpuDxrMs     = 0.0;
                hook.mLastCpuPresentMs = 0.0;
                g_RdLastSpliceFrame    = 0u;
                core::FrameTelemetry::Instance().ResetPerFrameCpuTimers();
                RenderDragonFrontend::Instance().SetLastFrameSpliced(false, false, false, false);
                RenderDragonFrontend::Instance().ResetForMenuExit();
                if (hook.mServices.logInfo != nullptr) {
                    hook.mServices.logInfo("[RD_MENU] Camera idle >45 frames; disarmed world splice for main menu");
                }
            }
        }
        if (hook.mRtvDescriptorSize == 0u && hook.mDevice != nullptr) {
            hook.mRtvDescriptorSize = hook.mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }
        if (hook.mFrameIndex == 1u && hook.mServices.logInfo != nullptr) {
            hook.mServices.logInfo("VibrantPT: first SwapChain::Present observed");
        }
        if (hook.mResizeSkipLogFrames > 0u) {
            --hook.mResizeSkipLogFrames;
        }
        if (hook.mCalibCapturing) {
            char summary[512]{};
            std::snprintf(
                summary, sizeof(summary),
                "[FRAME_SUMMARY] frame=%u out=%ux%u render=%ux%u "
                "c0=%p c1=%p c2=%p c3=%p c4=%p c5=%p d0=%p complete=%d camUpd=%d trig=%u dlssOk=%d tlas=%u emit=%u",
                hook.mFrameIndex,
                hook.mFrameRes.outputWidth, hook.mFrameRes.outputHeight,
                hook.mFrameRes.renderWidth, hook.mFrameRes.renderHeight,
                static_cast<void*>(hook.mFrameRes.colortex0),
                static_cast<void*>(hook.mFrameRes.colortex1),
                static_cast<void*>(hook.mFrameRes.colortex2),
                static_cast<void*>(hook.mFrameRes.colortex3),
                static_cast<void*>(hook.mFrameRes.colortex4),
                static_cast<void*>(hook.mFrameRes.colortex5),
                static_cast<void*>(hook.mFrameRes.depthtex0),
                hook.mFrameRes.IsComplete() ? 1 : 0,
                hook.mCameraUpdated ? 1 : 0,
                hook.mTriggerCount,
                hook.mLastDlssOk ? 1 : 0,
                hook.mActiveTlasInstances,
                hook.mActiveEmissiveCount
            );
            WriteCalibrationLine(summary);
            hook.mCalibCapturing = false;
            hook.mCalibFrameDone = true;
        } else if (!hook.mCalibFrameDone && hook.mCameraUpdated && hook.mFramesSinceCamera == 60u) {
            hook.mCalibCapturing    = true;
            hook.mCalibLinesInFrame = 0u;
            char hdr[160]{};
            std::snprintf(
                hdr, sizeof(hdr),
                "[FRAME_BEGIN] frame=%u trigger=inWorld60 out=%ux%u render=%ux%u",
                hook.mFrameIndex,
                hook.mFrameRes.outputWidth, hook.mFrameRes.outputHeight,
                hook.mFrameRes.renderWidth, hook.mFrameRes.renderHeight
            );
            WriteCalibrationLine(hdr);
        }
        // Zero jitter until projection-matrix jitter injection is active in Bedrock/RenderDragon
        hook.mCurrJitter = camera::JitterSample{};

        if (!hook.mDeviceReadyFired && hook.mDevice != nullptr && hook.mDeviceReadyCb) {
            hook.mDeviceReadyFired = true;
            readyCbToInvoke        = hook.mDeviceReadyCb;
            deviceForReadyCb       = hook.mDevice;
        }

        if (hook.mActiveTsFrameValid) {
            ++hook.mTimestampWriteIdx;
            hook.mActiveTsFrameValid = false;
            hook.mActiveTsCmdList    = nullptr;
        }
        if (hook.mTimestampWriteIdx >= 3u && hook.mTimestampReadback && hook.mGpuTimestampFreq > 0ull) {
            const uint32_t candidate = (hook.mTimestampWriteIdx - 3u) % kTimestampRingSlots;
            if (hook.mTsSlotExecuted[candidate]) {
                tsReadyToRead                  = true;
                tsReadSlot                     = candidate;
                tsHasFinal                     = hook.mTsSlotHasFinal[candidate];
                tsFreq                         = hook.mGpuTimestampFreq;
                tsRbRes                        = hook.mTimestampReadback.Get();
                hook.mTsSlotExecuted[candidate] = false;
                hook.mTsSlotHasFinal[candidate] = false;
            }
        }

        shouldCapture = hook.mCaptureActive;
        shouldPoll    = (!hook.mCaptureActive && !hook.mBenchActive && (hook.mFrameIndex % 15u == 0u));

        if (!hook.mGbufferSeenThisFrame && !RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            g_PendingCamQueue.clear();
        } else if (RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            // w68: If this Present frame had NO spliced world ExecuteCommandLists (e.g. mid-resize dimOk skip or hitch),
            // trim unconsumed cameras down to newest so g_PendingCamQueue never gains permanent +1 frame phase lag!
            if (!hook.mRdSplicedThisFrame) {
                while (g_PendingCamQueue.size() > 1u) {
                    g_PendingCamQueue.pop_front();
                }
                if (hook.mPendingResizeResetFrames > 0u) {
                    g_RdNeedsCamDrain.store(true, std::memory_order_release);
                }
            }
            hook.mRdSplicedThisFrame = false;
        }
        g_HasLatchedGbufferCamera    = false;
        hook.mLastRgba16fToSrv       = nullptr;
        hook.mGbufferSeenThisFrame       = false;
        hook.mDlssEvaluatedThisFrame     = false;
        hook.mOpaqueDepthCopiedThisFrame = false;
        for (auto it = g_DeferredOpaqueDepths.begin(); it != g_DeferredOpaqueDepths.end();) {
            if (it->framesLeft > 1u) {
                --it->framesLeft;
                ++it;
            } else {
                it = g_DeferredOpaqueDepths.erase(it);
            }
        }
    }

    if (worldResetCbToInvoke) {
        hook.TriggerWorldReset("menu_exit");
    }

    RenderDragonFrontend::Instance().InitializeOnce();
    RenderDragonFrontend::Instance().SetDevice(hook.mDevice);
    RenderDragonFrontend::Instance().OnPresent(curFrameIdx);
    RenderDragonDumper::Instance().OnPresent(
        hook.mDevice, curFrameIdx, hook.mFrameRes.outputWidth, hook.mFrameRes.outputHeight, swapFmt
    );

    if (SyncSettingsStoreToStreamline(hook.mStreamline)) {
        ID3D12Device*       dev = nullptr;
        ID3D12CommandQueue* q   = nullptr;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            dev                    = hook.mDevice;
            q                      = hook.mCommandQueue;
            hook.mResetDlssHistory = true;
            g_ReloadCooldownFrames = 8u;
        }
        uint32_t vramBefore = 0u, vramAfter = 0u, vramBudget = 0u;
        QueryLocalVramMb(dev, vramBefore, vramBudget);
        FlushCommandQueueIdle(dev, q);
        if (hook.mStreamline != nullptr) {
            hook.mStreamline->FreeViewportResources();
        }
        if (hook.mStateTracker != nullptr) {
            hook.mStateTracker->DeferReleaseScaledResources();
            hook.mStateTracker->DeferReleaseResources();
            for (uint32_t i = 0u; i < 4u; ++i) {
                hook.mStateTracker->TickDeferredReleases();
            }
        }
        QueryLocalVramMb(dev, vramAfter, vramBudget);
        char swBuf[224]{};
        std::snprintf(
            swBuf, sizeof(swBuf),
            "[DLSS_SWITCH_FREE] hooks=%d free1=%d off=%d free2=%d vram=%uMB->%uMB/%uMB",
            (hook.mStreamline && hook.mStreamline->HasPresentHooks()) ? 1 : 0,
            hook.mStreamline ? hook.mStreamline->LastFreeRes1() : -1,
            hook.mStreamline ? hook.mStreamline->LastFreeOffRes() : -1,
            hook.mStreamline ? hook.mStreamline->LastFreeRes2() : -1,
            vramBefore, vramAfter, vramBudget
        );
        WriteCalibrationLine(swBuf);
    }

    // One-click F8 overlay CSV benchmark trigger
    float benchDelaySec = 0.0f;
    if (const uint32_t benchReq = core::SettingsStore::Instance().ConsumeBenchmarkRequest(&benchDelaySec); benchReq > 0u) {
        char tmpDir[MAX_PATH]{};
        vibrantpt::core::GetLogDirA(MAX_PATH, tmpDir);
        const std::string csvPath = std::string(tmpDir) + "vibrantpt_bench.csv";
        if (RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
            core::FrameTelemetry::Instance().StartBenchCaptureDelayed(benchReq, benchDelaySec, csvPath);
        } else {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            if (!hook.mBenchActive) {
                hook.mBenchCsvPath      = csvPath;
                hook.mBenchTargetFrames = benchReq;
                hook.mBenchRows.clear();
                hook.mBenchRows.reserve(benchReq);
                hook.mBenchActive       = true;
            }
        }
    }

    if (RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
        ID3D12Device* devSnap = nullptr;
        uint32_t rw = 0u, rh = 0u, ow = 0u, oh = 0u, tlasC = 0u, emitC = 0u;
        bool camUpd = false;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            devSnap = hook.mDevice;
            rw = hook.mFrameRes.renderWidth;
            rh = hook.mFrameRes.renderHeight;
            ow = hook.mFrameRes.outputWidth;
            oh = hook.mFrameRes.outputHeight;
            tlasC = hook.mActiveTlasInstances;
            emitC = hook.mActiveEmissiveCount;
            camUpd = hook.mCameraUpdated;
        }
        const auto curSettings = core::SettingsStore::Instance().Snapshot();
        core::FrameTelemetry::Instance().RecordCpuReflexMs(hook.mStreamline ? hook.mStreamline->LastReflexSleepMs() : 0.0);
        core::FrameTelemetry::Instance().RecordSceneCounts(tlasC, emitC);
        core::FrameTelemetry::Instance().OnPresent(
            devSnap, curFrameIdx, rw, rh, ow, oh,
            curSettings.renderType,
            core::SettingsStore::Instance().EyeMedium(),
            0u,
            !camUpd,
            RenderDragonFrontend::Instance().LastFrameWasSpliced()
        );
    }

    // Flush completed GPU timestamp ring slot from 3 frames ago (zero stalls) and record benchmark CSV
    double tlasMs     = 0.0;
    double dsMs       = 0.0;
    double b0Ms       = 0.0;
    double b1VisMs    = 0.0;
    double b2TraceMs  = 0.0;
    double b3ResMs    = 0.0;
    double b4vMs      = 0.0;
    double b4aMs      = 0.0;
    double b4bMs      = 0.0;
    double b4CompMs   = 0.0;
    double rayqueryMs = 0.0;
    double dlssRrMs   = 0.0;
    double c2TransMs  = 0.0;
    double postMs     = 0.0;
    double finalMs    = 0.0;
    if (tsReadyToRead && tsRbRes != nullptr && tsFreq > 0ull) {
        const uint32_t    qBase = tsReadSlot * kQueriesPerSlot;
        const D3D12_RANGE rbRange{
            static_cast<SIZE_T>(qBase) * sizeof(uint64_t),
            static_cast<SIZE_T>(qBase + kQueriesPerSlot) * sizeof(uint64_t)
        };
        const D3D12_RANGE emptyWrite{ 0u, 0u };
        uint64_t*         tsPtr = nullptr;
        if (SUCCEEDED(tsRbRes->Map(0u, &rbRange, reinterpret_cast<void**>(&tsPtr))) && tsPtr != nullptr) {
            const uint64_t* q    = tsPtr + qBase;
            const double    toMs = 1000.0 / static_cast<double>(tsFreq);
            auto dt = [&](uint32_t a, uint32_t b) noexcept {
                return (q[a] > 0ull && q[b] > q[a]) ? static_cast<double>(q[b] - q[a]) * toMs : 0.0;
            };
            tlasMs     = dt(0u, 1u);
            dsMs       = dt(1u, 2u);
            b0Ms       = dt(2u, 3u);
            b1VisMs    = dt(3u, 4u);
            b2TraceMs  = dt(4u, 5u);
            b3ResMs    = dt(5u, 6u);
            b4vMs      = dt(6u, 7u);
            b4aMs      = dt(7u, 8u);
            b4bMs      = dt(8u, 9u);
            b4CompMs   = b4vMs + b4aMs + b4bMs;
            rayqueryMs = dt(1u, 9u);
            dlssRrMs   = dt(9u, 10u);
            c2TransMs  = dt(10u, 11u);
            postMs     = dt(11u, 12u);
            if (tsHasFinal) {
                finalMs = dt(12u, 13u);
            }
            tsRbRes->Unmap(0u, &emptyWrite);
        }
    }

    // Publish lightweight smoothed telemetry snapshot for the F8 ImGui overlay (~every 4 frames)
    {
        static uint32_t sTeleCounter = 0u;
        if ((++sTeleCounter & 3u) == 0u || overlay::ImGuiOverlay::Instance().IsVisible()) {
            ID3D12Device* tDev = nullptr;
            uint32_t tTlas = 0u, tEmit = 0u, tOutW = 0u, tOutH = 0u, tSwapW = 0u, tSwapH = 0u;
            {
                std::lock_guard<std::mutex> lock(hook.mMutex);
                tDev   = hook.mDevice;
                tTlas  = hook.mActiveTlasInstances;
                tEmit  = hook.mActiveEmissiveCount;
                tOutW  = hook.mFrameRes.outputWidth;
                tOutH  = hook.mFrameRes.outputHeight;
                tSwapW = hook.mLastSwapW;
                tSwapH = hook.mLastSwapH;
            }
            core::TelemetrySnapshot ts = core::SettingsStore::Instance().Telemetry();
            // Avoid redundant per-frame DXGI VRAM queries when FrameTelemetry already refreshes every 30 frames
            uint32_t tVramUsed = ts.vramUsageMb, tVramBudget = ts.vramBudgetMb;
            if (!RenderDragonFrontend::Instance().IsRenderDragonPrimary() || tVramBudget == 0u) {
                QueryLocalVramMb(tDev, tVramUsed, tVramBudget);
                core::SettingsStore::Instance().ApplyLowVramDefaultsIfFirstRun(tVramBudget);
            }
            ts.presentMs     = presentMs;
            ts.fps           = (presentMs > 0.1) ? (1000.0 / presentMs) : 0.0;
            if (tlasMs > 0.0 || dsMs > 0.0) {
                ts.tlasMs    = tlasMs;
                ts.dsMs      = dsMs;
                ts.b0Ms      = b0Ms;
                ts.b1VisMs   = b1VisMs;
                ts.b2TraceMs = b2TraceMs;
                ts.b3ResMs   = b3ResMs;
                ts.b4CompMs  = b4CompMs;
                ts.dlssMs    = dlssRrMs;
                ts.c2TransMs = c2TransMs;
                ts.postMs    = postMs;
                ts.finalMs   = finalMs;
            }
            ts.streamerMs    = g_LastCpuStreamerMs.load(std::memory_order_relaxed);
            ts.vramUsageMb   = tVramUsed;
            ts.vramBudgetMb  = tVramBudget;
            ts.renderW       = g_LoggedRenderW;
            ts.renderH       = g_LoggedRenderH;
            ts.outputW       = tOutW;
            ts.outputH       = tOutH;
            ts.swapW         = tSwapW;
            ts.swapH         = tSwapH;
            ts.detectedNativeChunks = interop::InteropHost::Instance().DetectedNativeDistBlocks() / 16.0f;
            ts.lodProviderConnected = interop::InteropHost::Instance().HasProvider();
            ts.activeTlas    = tTlas;
            ts.activeEmit    = tEmit;
            ts.eyeMedium     = core::SettingsStore::Instance().EyeMedium();
            core::SettingsStore::Instance().UpdateTelemetry(ts);
        }
    }

    // Embedded Hitch Profiler: gate strictly on active spliced gameplay, suppress Low Power State,
    // and populate GPU/streamer/VRAM metrics from FrameTelemetry so CSV rows never log all-zero GPU times.
    bool hitchCamReady = false;
    double cPreSnap = 0.0, cDxrSnap = 0.0, cPresSnap = 0.0;
    uint32_t hTlasSnap = 0u, hEmitSnap = 0u;
    ID3D12Device* hDevSnap = nullptr;
    {
        std::lock_guard<std::mutex> lock(hook.mMutex);
        hitchCamReady = hook.mCameraUpdated;
        cPreSnap      = hook.mLastCpuPreDxrMs;
        cDxrSnap      = hook.mLastCpuDxrMs;
        cPresSnap     = hook.mLastCpuPresentMs;
        hTlasSnap     = hook.mActiveTlasInstances;
        hEmitSnap     = hook.mActiveEmissiveCount;
        hDevSnap      = hook.mDevice;
        if (!hook.mBenchActive) {
            hook.mLastCpuPreDxrMs  = 0.0;
            hook.mLastCpuDxrMs     = 0.0;
            hook.mLastCpuPresentMs = 0.0;
        }
    }
    const auto hitchTel = core::SettingsStore::Instance().Telemetry();
    const bool hitchSplicedNow = RenderDragonFrontend::Instance().LastFrameWasSpliced() || ((g_RdLastSpliceFrame > 0u) && (curFrameIdx >= g_RdLastSpliceFrame) && ((curFrameIdx - g_RdLastSpliceFrame) <= 2u));
    const double hitchRfxMs = (hook.mStreamline != nullptr) ? hook.mStreamline->LastReflexSleepMs() : 0.0;
    const double hitchP50Ms = hitchTel.p50Ms;
    const double hTlasMs    = (tlasMs     > 0.0) ? tlasMs     : hitchTel.tlasMs;
    const double hB0Ms      = (b0Ms       > 0.0) ? b0Ms       : hitchTel.b0Ms;
    const double hB1VisMs   = (b1VisMs    > 0.0) ? b1VisMs    : hitchTel.b1VisMs;
    const double hB2TraceMs = (b2TraceMs  > 0.0) ? b2TraceMs  : hitchTel.b2TraceMs;
    const double hB3ResMs   = (b3ResMs    > 0.0) ? b3ResMs    : hitchTel.b3ResMs;
    const double hB4CompMs  = (b4CompMs   > 0.0) ? b4CompMs   : hitchTel.b4CompMs;
    const double hRayqMs    = (rayqueryMs > 0.0) ? rayqueryMs : hitchTel.rayqueryMs;
    const double hDlssMs    = (dlssRrMs   > 0.0) ? dlssRrMs   : hitchTel.dlssMs;
    const double hC2Ms      = (c2TransMs  > 0.0) ? c2TransMs  : hitchTel.c2TransMs;
    const double hPostMs    = (postMs     > 0.0) ? postMs     : hitchTel.postMs;
    const double hFinalMs   = (finalMs    > 0.0) ? finalMs    : hitchTel.finalMs;
    const double legacyGpuSum = tlasMs + dsMs + rayqueryMs + dlssRrMs + c2TransMs + postMs + finalMs;
    const double gpuTotalMsHitch = (legacyGpuSum > 0.0) ? legacyGpuSum : hitchTel.totalVptGpuMs;
    const bool hitchLowPower = (hitchP50Ms >= 80.0) || (presentMs >= 80.0 && hitchRfxMs < 0.05 && gpuTotalMsHitch < 8.0);
    if (presentMs > 16.67 && hitchCamReady && hitchSplicedNow && !hitchLowPower) {
        const double cPre  = cPreSnap;
        const double cDxr  = cDxrSnap;
        const double cPres = cPresSnap;
        const uint32_t hTlas = hTlasSnap;
        const uint32_t hEmit = hEmitSnap;
        ID3D12Device* hDev   = hDevSnap;
        static uint32_t sCachedVramUsedMb = 0u, sCachedVramBudgetMb = 0u, sVramPollTick = 0u;
        if (hitchTel.vramBudgetMb == 0u && (sVramPollTick++ & 31u) == 0u) {
            QueryLocalVramMb(hDev, sCachedVramUsedMb, sCachedVramBudgetMb);
        }
        const uint32_t hVramUsedMb   = (hitchTel.vramBudgetMb > 0u) ? hitchTel.vramUsageMb  : sCachedVramUsedMb;
        const uint32_t hVramBudgetMb = (hitchTel.vramBudgetMb > 0u) ? hitchTel.vramBudgetMb : sCachedVramBudgetMb;
        const double legacyStreamMs  = g_LastCpuStreamerMs.exchange(0.0, std::memory_order_relaxed);
        const double cStream         = (legacyStreamMs > 0.0) ? legacyStreamMs : hitchTel.streamerMs;
        const double gpuTotalMs      = gpuTotalMsHitch;
        const char* culprit = "HOST_SYNC/DWM";
        if (presentMs > 25.0 && (gpuTotalMs + cDxr + cStream) < presentMs * 0.55) {
            culprit = "HOST_GAMELOGIC";
        } else {
            double maxStage = 6.0;
            if (hRayqMs          > maxStage) { maxStage = hRayqMs;          culprit = "GPU_RAYQUERY"; }
            if (hTlasMs          > maxStage) { maxStage = hTlasMs;          culprit = "GPU_TLAS"; }
            if (hDlssMs          > maxStage) { maxStage = hDlssMs;          culprit = "GPU_DLSS"; }
            if (hC2Ms            > maxStage) { maxStage = hC2Ms;            culprit = "GPU_TRANSLUCENT"; }
            if (hitchTel.glassMs > maxStage) { maxStage = hitchTel.glassMs; culprit = "GPU_GLASS"; }
            if (hPostMs          > maxStage) { maxStage = hPostMs;          culprit = "GPU_POST"; }
            if (hFinalMs         > maxStage) { maxStage = hFinalMs;         culprit = "GPU_FINAL"; }
            if (cPre             > maxStage) { maxStage = cPre;             culprit = "CPU_PREDXR"; }
            if (cDxr             > maxStage) { maxStage = cDxr;             culprit = "CPU_DXR"; }
            if (cPres            > maxStage) { maxStage = cPres;            culprit = "CPU_PRESENT"; }
            if (cStream          > maxStage) { maxStage = cStream;          culprit = "CPU_STREAMER"; }
        }

        // Route all vibrantpt_hitch.log writes exclusively through AsyncLogger (single worker thread, single FILE*)
        // to eliminate concurrent ofstream vs AsyncLogger line interleaving!
        static std::atomic<bool> sHitchHeaderInit{ false };
        if (!sHitchHeaderInit.exchange(true, std::memory_order_acq_rel)) {
            char tmpDir[MAX_PATH]{};
            vibrantpt::core::GetLogDirA(MAX_PATH, tmpDir);
            core::AsyncLogger::Instance().EnqueueOverwrite(
                std::string(tmpDir) + "vibrantpt_hitch.log",
                "frame,present_ms,culprit,tlas_ms,ds_ms,b0_ms,b1_vis_ms,b2_trace_ms,b3_res_ms,b4_comp_ms,rayquery_ms,dlss_ms,c2_trans_ms,post_ms,final_ms,cpu_predxr_ms,cpu_dxr_ms,cpu_present_ms,cpu_streamer_ms,tlas,emit,vram_mb,budget_mb\n"
            );
        }
        char hBuf[512]{};
        std::snprintf(
            hBuf, sizeof(hBuf),
            "%u,%.2f,%s,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%u\n",
            curFrameIdx, presentMs, culprit, hTlasMs, dsMs, hB0Ms, hB1VisMs, hB2TraceMs, hB3ResMs, hB4CompMs,
            hRayqMs, hDlssMs, hC2Ms, hPostMs, hFinalMs,
            cPre, cDxr, cPres, cStream, hTlas, hEmit, hVramUsedMb, hVramBudgetMb
        );
        core::AsyncLogger::Instance().LogHitch(hBuf);
    } else {
        g_LastCpuStreamerMs.store(0.0, std::memory_order_relaxed);
    }

    if (presentMs > 0.0 && hook.mBenchActive) {
        std::vector<PerfSampleRow> flushRows;
        std::string                flushPath;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            if (hook.mBenchActive && (b4CompMs > 0.0 || dlssRrMs > 0.0)) {
                hook.mBenchRows.push_back(PerfSampleRow{
                    curFrameIdx,
                    presentMs,
                    tlasMs,
                    dsMs,
                    b0Ms,
                    b1VisMs,
                    b2TraceMs,
                    b3ResMs,
                    b4CompMs,
                    b4vMs,
                    b4aMs,
                    b4bMs,
                    rayqueryMs,
                    dlssRrMs,
                    c2TransMs,
                    postMs,
                    finalMs,
                    hook.mLastCpuPreDxrMs,
                    hook.mLastCpuDxrMs,
                    hook.mLastCpuPresentMs
                });
                if (hook.mBenchRows.size() >= hook.mBenchTargetFrames) {
                    flushRows          = std::move(hook.mBenchRows);
                    flushPath          = hook.mBenchCsvPath;
                    hook.mBenchRows.clear();
                    hook.mBenchActive  = false;
                }
            }
            hook.mLastCpuPreDxrMs  = 0.0;
            hook.mLastCpuDxrMs     = 0.0;
            hook.mLastCpuPresentMs = 0.0;
        }
        if (!flushRows.empty() && !flushPath.empty()) {
            std::ofstream csvOut(flushPath, std::ios::trunc);
            if (csvOut.is_open()) {
                csvOut << "frame_idx,present_ms,tlas_ms,ds_ms,b0_ms,b1_vis_ms,b2_trace_ms,b3_res_ms,b4_comp_ms,b4v_ms,b4a_ms,b4b_ms,rayquery_ms,dlss_rr_ms,c2_trans_ms,post_ms,final_ms,cpu_predxr_ms,cpu_dxr_ms,cpu_present_ms\n";
                char rowBuf[448]{};
                for (const PerfSampleRow& r : flushRows) {
                    std::snprintf(
                        rowBuf, sizeof(rowBuf),
                        "%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                        r.frameIdx, r.presentMs, r.tlasMs, r.dsMs, r.b0Ms, r.b1VisMs, r.b2TraceMs, r.b3ResMs, r.b4CompMs,
                        r.b4vMs, r.b4aMs, r.b4bMs,
                        r.rayqueryMs, r.dlssRrMs, r.c2TransMs, r.postMs, r.finalMs,
                        r.cpuPreDxrMs, r.cpuDxrMs, r.cpuPresentMs
                    );
                    csvOut << rowBuf;
                }
            }
            std::error_code ec;
            std::filesystem::remove(
                GetTempBenchTriggerPath(), ec
            );
            std::ofstream doneF(flushPath + ".done", std::ios::trunc);
            if (doneF.is_open()) {
                doneF << "rows=" << flushRows.size() << "\n";
            }
        }
    }

    if (shouldCapture) {
        hook.CaptureFrameBeforePresent();
    } else if (shouldPoll) {
        hook.PollControlFiles();
    }

    if (needAttachStreamline && hook.mStreamline != nullptr && hook.mDevice != nullptr) {
        ScopedInternalGuard guard;
        if (hook.mStreamline->EnsureInitialized(hook.mServices.logInfo)) {
            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (hook.mSwapChain != nullptr) {
                Microsoft::WRL::ComPtr<IDXGIFactory> fac;
                if (SUCCEEDED(hook.mSwapChain->GetParent(IID_PPV_ARGS(&fac)))) {
                    fac->EnumAdapters(0, &adapter);
                }
            }
            const bool attached = hook.mStreamline->AttachD3D12Device(hook.mDevice, adapter.Get());
            if (attached) {
                if (hook.mServices.logInfo) {
                    char ubuf[192]{};
                    std::snprintf(ubuf, sizeof(ubuf), "[VibrantPT] Upscaler attached to D3D12 device: %s (%s)",
                                  hook.mStreamline->ActiveUpscalerName(),
                                  hook.mStreamline->IsDLSSRRSupported() ? "DLSS-RR" : hook.mStreamline->CrossVendorProviderVersion());
                    hook.mServices.logInfo(ubuf);
                }
            } else if (hook.mServices.logWarn) {
                hook.mServices.logWarn("[VibrantPT] No hardware upscaler attached; running Native");
            }
            // Seamless device & upscaler auto-profile (100% no-op on Windows NVIDIA RTX with DLSS-RR)
            bool isWineEnv = false;
            if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
                isWineEnv = (::GetProcAddress(ntdll, "wine_get_version") != nullptr);
            }
            bool isHandheldEnv = false;
            wchar_t sdEnv[16]{};
            if ((::GetEnvironmentVariableW(L"SteamDeck", sdEnv, 16u) > 0u && sdEnv[0] == L'1') ||
                (::GetEnvironmentVariableW(L"STEAM_DECK", sdEnv, 16u) > 0u && sdEnv[0] == L'1')) {
                isHandheldEnv = true;
            }
            if (!isHandheldEnv && hook.mDevice != nullptr) {
                Microsoft::WRL::ComPtr<IDXGIFactory4> fac4;
                if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac4))) && fac4) {
                    const LUID luid = hook.mDevice->GetAdapterLuid();
                    Microsoft::WRL::ComPtr<IDXGIAdapter1> adp1;
                    DXGI_ADAPTER_DESC1 ad{};
                    if (SUCCEEDED(fac4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adp1))) && adp1 && SUCCEEDED(adp1->GetDesc1(&ad))) {
                        if ((ad.VendorId == 0x1002u && (ad.DeviceId == 0x1435u || ad.DeviceId == 0x163Fu)) ||
                            std::wcsstr(ad.Description, L"Custom GPU 0405") != nullptr ||
                            std::wcsstr(ad.Description, L"Custom GPU 0932") != nullptr ||
                            std::wcsstr(ad.Description, L"VANGOGH") != nullptr ||
                            std::wcsstr(ad.Description, L"VanGogh") != nullptr ||
                            std::wcsstr(ad.Description, L"Sephiroth") != nullptr) {
                            isHandheldEnv = true;
                        }
                    }
                }
            }
            char upLabel[96]{};
            if (hook.mStreamline->IsDLSSRRSupported()) {
                std::snprintf(upLabel, sizeof(upLabel), "NVIDIA DLSS-RR");
            } else if (hook.mStreamline->IsCrossVendorSupported()) {
                std::snprintf(upLabel, sizeof(upLabel), "%s (%s)",
                              hook.mStreamline->ActiveUpscalerName(),
                              hook.mStreamline->CrossVendorProviderVersion());
            } else {
                std::snprintf(upLabel, sizeof(upLabel), "Native (No Upscaler)");
            }
            core::SettingsStore::Instance().ApplySeamlessHardwareProfile(
                hook.mStreamline->IsDLSSRRSupported(),
                hook.mStreamline->IsCrossVendorSupported(),
                isHandheldEnv,
                isWineEnv,
                upLabel,
                hook.mServices.logInfo
            );
            SyncSettingsStoreToStreamline(hook.mStreamline);
        }
        if (needQueryOptimal) {
            uint32_t rw = 0u;
            uint32_t rh = 0u;
            hook.mStreamline->QueryOptimalSettings(optOutW, optOutH, rw, rh);
            std::lock_guard<std::mutex> lock(hook.mMutex);
            if (hook.mFrameRes.renderWidth == 0u) {
                hook.mFrameRes.renderWidth  = rw;
                hook.mFrameRes.renderHeight = rh;
            }
        }
    }

    if (readyCbToInvoke && deviceForReadyCb != nullptr) {
        ScopedInternalGuard guard;
        readyCbToInvoke(deviceForReadyCb);
        interop::InteropHost::Instance().NotifyDeviceReady(deviceForReadyCb, hook.mCommandQueue);
    }

    if (hook.mStateTracker != nullptr) {
        const uint64_t completedFence = hook.mRdSpliceFence ? hook.mRdSpliceFence->GetCompletedValue() : 0ull;
        hook.mStateTracker->TickDeferredReleases(completedFence);
    }

    // In-game F8 D3D12 ImGui Settings & Telemetry Overlay (rendered directly onto the swapchain backbuffer)
    {
        ID3D12Device*       ovDev = nullptr;
        ID3D12CommandQueue* ovQ   = nullptr;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            ovDev = hook.mDevice;
            ovQ   = hook.mCommandQueue;
        }
        if (ovDev != nullptr && ovQ != nullptr && !IsProcessTerminating()) {
            ScopedInternalGuard guard;
            overlay::ImGuiOverlay::Instance().RenderOnPresent(ovDev, ovQ, self);
        }
    }

    const auto presSnap = core::SettingsStore::Instance().Snapshot();
    const uint32_t wantLat = static_cast<uint32_t>(std::clamp(presSnap.maxFrameLatency, 1, 3));
    if (self != nullptr && g_AppliedMaxFrameLatency.load(std::memory_order_acquire) != wantLat) hook.ApplySwapChainMaxFrameLatency(self, wantLat);
    const bool unlockVsync = presSnap.unlockVsync;
    const UINT effSyncInterval = unlockVsync ? 0u : SyncInterval;
    UINT effFlags = Flags;
    if (unlockVsync && effSyncInterval == 0u && (Flags & DXGI_PRESENT_TEST) == 0u &&
        g_SwapChainAllowTearingApplied.load(std::memory_order_acquire)) {
        BOOL isExclFs = FALSE;
        if (self != nullptr && SUCCEEDED(self->GetFullscreenState(&isExclFs, nullptr)) && isExclFs == FALSE) {
            effFlags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }
    const uint32_t presentFrameIdx = (curFrameIdx > 0u) ? (curFrameIdx - 1u) : 0u;
    if (hook.mStreamline != nullptr && !IsProcessTerminating()) {
        hook.mStreamline->MarkPclPresent(true, presentFrameIdx);
        hook.mStreamline->OnBeforePresent(self, effSyncInterval, effFlags);
    }
    static uint64_t sLastPaceSig = UINT64_MAX;
    const uint64_t paceSig = (static_cast<uint64_t>(SyncInterval) << 48u) | (static_cast<uint64_t>(effSyncInterval) << 32u) | (static_cast<uint64_t>(effFlags) << 16u) | g_AppliedMaxFrameLatency.load(std::memory_order_relaxed);
    if (paceSig != sLastPaceSig && RenderDragonFrontend::Instance().IsRenderDragonPrimary()) {
        sLastPaceSig = paceSig;
        char pbuf[192]{};
        std::snprintf(pbuf, sizeof(pbuf), "[PRESENT_PACE] SyncInterval=%u eff=%u Flags=0x%X effFlags=0x%X maxLat=%u", SyncInterval, effSyncInterval, Flags, effFlags, g_AppliedMaxFrameLatency.load(std::memory_order_relaxed));
        WriteCalibrationLine(pbuf);
        if (hook.mServices.logInfo != nullptr) {
            hook.mServices.logInfo(pbuf);
        }
    }
    LARGE_INTEGER presQpc0{}, presQpc1{};
    QueryPerformanceCounter(&presQpc0);
    HRESULT hr = hook.mOrigPresent(self, effSyncInterval, effFlags);
    if (FAILED(hr) && effFlags != Flags) {
        hr = hook.mOrigPresent(self, effSyncInterval, Flags);
    }
    QueryPerformanceCounter(&presQpc1);
    if (hook.mStreamline != nullptr && !IsProcessTerminating()) {
        hook.mStreamline->OnAfterPresent(Flags);
        hook.mStreamline->MarkPclPresent(false, presentFrameIdx);
        hook.mStreamline->OnReflexFrameBegin(curFrameIdx);
    }
    {
        std::lock_guard<std::mutex> lock(hook.mMutex);
        if (hook.mQpcFreq.QuadPart > 0) {
            hook.mLastCpuPresentMs =
                static_cast<double>(presQpc1.QuadPart - presQpc0.QuadPart) * 1000.0 /
                static_cast<double>(hook.mQpcFreq.QuadPart);
        }
    }
    if (FAILED(hr)) {
        bool     shouldLog = false;
        uint32_t frameIdx  = 0u;
        uint32_t tlasCnt   = 0u;
        uint32_t emitCnt   = 0u;
        HRESULT  reason    = S_OK;
        {
            std::lock_guard<std::mutex> lock(hook.mMutex);
            if (!hook.mDeviceRemovedLogged) {
                hook.mDeviceRemovedLogged = true;
                shouldLog                 = true;
                frameIdx                  = hook.mFrameIndex;
                tlasCnt                   = hook.mActiveTlasInstances;
                emitCnt                   = hook.mActiveEmissiveCount;
                if (hook.mDevice != nullptr) {
                    reason = hook.mDevice->GetDeviceRemovedReason();
                }
            }
        }
        if (shouldLog) {
            char errBuf[256]{};
            std::snprintf(
                errBuf, sizeof(errBuf),
                "[PRESENT_ERR] hr=0x%08lX reason=0x%08lX frame=%u tlas=%u emit=%u",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(reason),
                frameIdx,
                tlasCnt,
                emitCnt
            );
            WriteCalibrationLine(errBuf);
            if (hook.mDevice != nullptr) {
                Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> dred;
                if (SUCCEEDED(hook.mDevice->QueryInterface(IID_PPV_ARGS(&dred))) && dred) {
                    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bo{};
                    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bo))) {
                        uint32_t listCount = 0u;
                        for (const D3D12_AUTO_BREADCRUMB_NODE* n = bo.pHeadAutoBreadcrumbNode; n != nullptr && listCount < 64u; n = n->pNext, ++listCount) {
                            const uint32_t last  = (n->pLastBreadcrumbValue != nullptr) ? *n->pLastBreadcrumbValue : 0u;
                            if (last >= n->BreadcrumbCount) continue; // fully completed list
                            char nb[512]{};
                            char nameA[96]{};
                            if (n->pCommandListDebugNameW != nullptr) {
                                WideCharToMultiByte(CP_UTF8, 0, n->pCommandListDebugNameW, -1, nameA, sizeof(nameA) - 1, nullptr, nullptr);
                            }
                            std::snprintf(nb, sizeof(nb),
                                "[DRED_BREADCRUMB] list=%s lastBreadcrumb=%u count=%u",
                                nameA[0] ? nameA : "(unnamed)", last, n->BreadcrumbCount);
                            WriteCalibrationLine(nb);
                            if (n->pCommandHistory != nullptr) {
                                const uint32_t lo = (last > 3u) ? last - 3u : 0u;
                                const uint32_t hi = std::min<uint32_t>(n->BreadcrumbCount, last + 4u);
                                for (uint32_t i = lo; i < hi; ++i) {
                                    char ob[128]{};
                                    std::snprintf(ob, sizeof(ob), "[DRED_OP] idx=%u op=%d%s",
                                        i, static_cast<int>(n->pCommandHistory[i]), (i == last) ? " <-- next/hung" : "");
                                    WriteCalibrationLine(ob);
                                }
                            }
                        }
                    }
                    D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
                    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA != 0ull) {
                        char pb[128]{};
                        std::snprintf(pb, sizeof(pb), "[DRED_PAGEFAULT] VA=0x%llX",
                            static_cast<unsigned long long>(pf.PageFaultVA));
                        WriteCalibrationLine(pb);
                    }
                }
            }
            if (hook.mServices.logError != nullptr) {
                hook.mServices.logError(errBuf);
            }
        }
    }
    return hr;
}

void D3D12Runtime::PrepareForSwapChainResize() noexcept {
    ID3D12Device*       preDev = nullptr;
    ID3D12CommandQueue* preQ   = nullptr;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        preDev = mDevice;
        preQ   = mCommandQueue;
    }
    if (!IsProcessTerminating()) {
        overlay::ImGuiOverlay::Instance().OnBeforeResize();
        interop::InteropHost::Instance().NotifyBeforeResize();
        RenderDragonFrontend::Instance().OnBeforeResize();
        dxr::ActorGeometryCapture::Instance().ResetAllCaptures();
    }
    if (!IsProcessTerminating()) {
        // w48: Always flush and release sized resources on ResizeBuffers (UWP Bedrock passes Width=0, Height=0!)
        FlushCommandQueueIdle(preDev, preQ);
        ReleaseRdSpliceResources();
        g_FinalPostPass.DeferReleaseSizedResources();
        if (mStateTracker != nullptr) {
            mStateTracker->DeferReleaseScaledResources();
            mStateTracker->DeferReleaseResources();
            for (uint32_t ti = 0u; ti < 4u; ++ti) mStateTracker->TickDeferredReleases();
        }
        if (mStreamline != nullptr) {
            mStreamline->FreeViewportResources();
        }
    }
}

void D3D12Runtime::FinishSwapChainResize(IDXGISwapChain* self, UINT Width, UINT Height) noexcept {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        // w64: Only erase stale RTV entries matching destroyed swapchain backbuffers;
        // preserve non-backbuffer MRT heaps that Bedrock hasn't recreated yet.
        for (ID3D12Resource* oldBb : mSwapchainBackbuffers) {
            for (auto it = mRtvToResource.begin(); it != mRtvToResource.end(); ) {
                if (it->second == oldBb) {
                    it = mRtvToResource.erase(it);
                } else {
                    ++it;
                }
            }
        }
        mSwapchainBackbuffers.clear();
        mHdrRgba16fTargets.clear();
        g_PendingCamQueue.clear();
        g_RdNeedsCamDrain.store(true, std::memory_order_release);
        mPendingResizeResetFrames = 8u;
        mResizeDiagLogFrames      = 10u;
        mResizeSkipLogFrames      = 30u;
        SetResizeResetFramesRemaining(8u);
        mRdSplicedThisFrame       = false;
        mFrameRes.colortex0       = nullptr;
        mFrameRes.colortex1       = nullptr;
        mFrameRes.colortex2       = nullptr;
        mFrameRes.colortex3       = nullptr;
        mFrameRes.colortex4       = nullptr;
        mFrameRes.colortex5       = nullptr;
        mFrameRes.colortex6       = nullptr;
        mFrameRes.colortex7       = nullptr;
        mFrameRes.depthtex0       = nullptr;
        mOpaqueDepthCopiedThisFrame = false;
        mOpaqueDepthTex.Reset();
        mOpaqueDepthW             = 0u;
        mOpaqueDepthH             = 0u;
        g_DeferredOpaqueDepths.clear();
        mFrameRes.renderWidth     = 0u;
        mFrameRes.renderHeight    = 0u;
        UINT outW = Width;
        UINT outH = Height;
        if (self != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
                if (mSwapChain.Get() != sc3.Get()) {
                    mSwapChain = sc3;
                }
                DXGI_SWAP_CHAIN_DESC1 scDesc1{};
                if (SUCCEEDED(sc3->GetDesc1(&scDesc1))) {
                    if (outW == 0u || outH == 0u) {
                        outW = scDesc1.Width;
                        outH = scDesc1.Height;
                    }
                    // w70: Immediately repopulate mSwapchainBackbuffers so the very first OMSetRenderTargets
                    // after ResizeBuffers/ResizeBuffers1 knows firstRtvIsBackbuffer==true (protects UIText & preHudLdr!).
                    for (UINT i = 0u; i < scDesc1.BufferCount; ++i) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                        if (SUCCEEDED(sc3->GetBuffer(i, IID_PPV_ARGS(&bb)))) {
                            mSwapchainBackbuffers.push_back(bb.Get());
                        }
                    }
                }
            } else if (outW == 0u || outH == 0u) {
                DXGI_SWAP_CHAIN_DESC scDesc{};
                if (SUCCEEDED(self->GetDesc(&scDesc))) {
                    outW = scDesc.BufferDesc.Width;
                    outH = scDesc.BufferDesc.Height;
                }
            }
        }
        mLastSwapW             = outW;
        mLastSwapH             = outH;
        mFrameRes.outputWidth  = outW;
        mFrameRes.outputHeight = outH;
        mResetDlssHistory      = true;
        mLastRgba16fToSrv      = nullptr;
        mGbufferSeenThisFrame  = false;
        mDlssEvaluatedThisFrame = false;
        g_HasLatchedGbufferCamera = false;
        g_HasHdrRgba16fBurst  = false;
        g_ReloadCooldownFrames = 8u;
        g_PendingCamQueue.clear();
        if (mStateTracker != nullptr) {
            mStateTracker->DeferReleaseScaledResources(mRdSpliceFenceVal);
            mStateTracker->DeferReleaseResources(mRdSpliceFenceVal);
        }
        mCaptureReadback.Reset();
        mCaptureReadbackBytes  = 0ull;
        mHdrReadbackC0.Reset();
        mHdrBytesC0            = 0ull;
        mHdrReadbackC5.Reset();
        mHdrBytesC5            = 0ull;
        mCamera.InvalidateHistory();
        mSimplePtCam.InvalidateHistory();
        if (mStateTracker != nullptr) {
            mStateTracker->RequestVolumetricReset();
        }
        {
            char rbBuf[160]{};
            std::snprintf(rbBuf, sizeof(rbBuf), "[RESIZE_DIAG] ResizeBuffers out=%ux%u bb=%zu (reset=6)",
                outW, outH, mSwapchainBackbuffers.size());
            WriteCalibrationLine(rbBuf);
        }
    }
    // w77: Preserve world-space SHaRC cache across swapchain resize (keep RequestFullWorldReset ONLY in TriggerWorldReset).
    if (mStateTracker != nullptr) {
        mStateTracker->DeferReleaseResources(mRdSpliceFenceVal);
    }
}

void D3D12Runtime::ApplySwapChainMaxFrameLatency(IDXGISwapChain* sc, uint32_t targetLat) noexcept {
    if (!sc) return;
    const uint32_t cl = std::clamp(targetLat, 1u, 3u);
    Microsoft::WRL::ComPtr<IDXGISwapChain2> sc2;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc2))) || !sc2) return;
    UINT cur = 0u; const HRESULT qHr = sc2->GetMaximumFrameLatency(&cur);
    ScopedInternalGuard guard;
    const HRESULT sHr = mOrigSetMaxFrameLatency ? mOrigSetMaxFrameLatency(sc2.Get(), cl) : sc2->SetMaximumFrameLatency(cl);
    if (SUCCEEDED(sHr)) g_AppliedMaxFrameLatency.store(cl, std::memory_order_release);
    char b[192]{}; std::snprintf(b, sizeof(b), "[SWAPCHAIN_LATENCY] apply cur=%u(0x%08X) -> target=%u hr=0x%08X", cur, static_cast<unsigned>(qHr), cl, static_cast<unsigned>(sHr));
    D3D12Runtime::LogInfoLine(b);
}
HRESULT STDMETHODCALLTYPE D3D12Runtime::HookSetMaximumFrameLatency(IDXGISwapChain2* self, UINT MaxLatency) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0 || !hook.mOrigSetMaxFrameLatency) return hook.mOrigSetMaxFrameLatency ? hook.mOrigSetMaxFrameLatency(self, MaxLatency) : S_OK;
    const uint32_t want = static_cast<uint32_t>(std::clamp(core::SettingsStore::Instance().Snapshot().maxFrameLatency, 1, 3));
    const UINT eff = (want >= 2u && MaxLatency < want) ? want : MaxLatency;
    const HRESULT hr = hook.mOrigSetMaxFrameLatency(self, eff);
    if (SUCCEEDED(hr)) g_AppliedMaxFrameLatency.store(eff, std::memory_order_release);
    static std::atomic<uint32_t> sCnt{ 0u };
    if (sCnt.fetch_add(1u, std::memory_order_relaxed) < 8u) { char b[160]{}; std::snprintf(b, sizeof(b), "[SWAPCHAIN_LATENCY] app=%u -> eff=%u hr=0x%08X", MaxLatency, eff, static_cast<unsigned>(hr)); D3D12Runtime::LogInfoLine(b); }
    return hr;
}
HRESULT STDMETHODCALLTYPE D3D12Runtime::HookResizeBuffers(
    IDXGISwapChain* self,
    UINT            BufferCount,
    UINT            Width,
    UINT            Height,
    DXGI_FORMAT     NewFormat,
    UINT            SwapChainFlags
) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0) {
        return hook.mOrigResizeBuffers(self, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }
    hook.PrepareForSwapChainResize();
    SimpleGBufferFrontend::Instance().OnBeforeResize();
    const UINT effFlags = g_SwapChainAllowTearingApplied.load(std::memory_order_acquire) ? (SwapChainFlags | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : SwapChainFlags;
    HRESULT hr = hook.mOrigResizeBuffers(self, BufferCount, Width, Height, NewFormat, effFlags);
    if (FAILED(hr) && effFlags != SwapChainFlags) {
        hr = hook.mOrigResizeBuffers(self, BufferCount, Width, Height, NewFormat, SwapChainFlags);
        if (SUCCEEDED(hr)) {
            g_SwapChainAllowTearingApplied.store((SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u, std::memory_order_release);
        }
    }
    if (SUCCEEDED(hr)) {
        hook.FinishSwapChainResize(self, Width, Height);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12Runtime::HookResizeBuffers1(
    IDXGISwapChain3* self,
    UINT             BufferCount,
    UINT             Width,
    UINT             Height,
    DXGI_FORMAT      Format,
    UINT             SwapChainFlags,
    const UINT*      pCreationNodeMask,
    IUnknown* const* ppPresentQueue
) {
    auto& hook = Instance();
    if (g_InternalCallDepth > 0) {
        return hook.mOrigResizeBuffers1(self, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
    }
    hook.PrepareForSwapChainResize();
    SimpleGBufferFrontend::Instance().OnBeforeResize();
    const UINT effFlags = g_SwapChainAllowTearingApplied.load(std::memory_order_acquire) ? (SwapChainFlags | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : SwapChainFlags;
    HRESULT hr = hook.mOrigResizeBuffers1(self, BufferCount, Width, Height, Format, effFlags, pCreationNodeMask, ppPresentQueue);
    if (FAILED(hr) && effFlags != SwapChainFlags) {
        hr = hook.mOrigResizeBuffers1(self, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
        if (SUCCEEDED(hr)) {
            g_SwapChainAllowTearingApplied.store((SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u, std::memory_order_release);
        }
    }
    if (SUCCEEDED(hr)) {
        hook.FinishSwapChainResize(self, Width, Height);
    }
    return hr;
}

namespace {
std::atomic<uint64_t> g_WorldResetEpoch{ 0ull };
std::atomic<uint32_t> g_ResizeResetFramesMirror{ 0u };
} // namespace

uint32_t D3D12Runtime::ResizeResetFramesRemaining() noexcept {
    return g_ResizeResetFramesMirror.load(std::memory_order_acquire);
}

void D3D12Runtime::SetResizeResetFramesRemaining(uint32_t frames) noexcept {
    g_ResizeResetFramesMirror.store(frames, std::memory_order_release);
}

uint64_t D3D12Runtime::WorldResetEpoch() noexcept {
    return g_WorldResetEpoch.load(std::memory_order_acquire);
}

void D3D12Runtime::ProcessPendingWorldResetOnRenderThread() noexcept {
    const bool doWorldReset   = mPendingWorldReset.exchange(false, std::memory_order_acq_rel);
    const bool doLegacyReload = mPendingLegacyReload.exchange(false, std::memory_order_acq_rel);
    if (!doWorldReset && !doLegacyReload) {
        return;
    }
    if (mRdSpliceFence != nullptr && mRdSpliceFenceEvent != nullptr) {
        const uint64_t waitVal = mRdSpliceFenceVal;
        if (waitVal > mRdSpliceFence->GetCompletedValue()) {
            if (SUCCEEDED(mRdSpliceFence->SetEventOnCompletion(waitVal, mRdSpliceFenceEvent))) {
                WaitForSingleObject(mRdSpliceFenceEvent, 1000u);
            }
        }
    }
    if (doLegacyReload) {
        FlushCommandQueueIdle(mDevice, mCommandQueue);
        if (mStreamline != nullptr) {
            mStreamline->FreeViewportResources();
        }
        if (mStateTracker != nullptr) {
            mStateTracker->DeferReleaseScaledResources();
            mStateTracker->DeferReleaseResources();
        }
        std::lock_guard<std::mutex> lock(mMutex);
        mOpaqueDepthTex.Reset();
        mOpaqueDepthW = 0u;
        mOpaqueDepthH = 0u;
        g_DeferredOpaqueDepths.clear();
    }
    if (doWorldReset) {
        // Only reset render-thread-owned mPreActorDepth after splice fence drain on the render thread!
        mPreActorDepth.Reset();
    }
}

void D3D12Runtime::TriggerWorldReset(const char* reason) noexcept {
    // Signal render thread to drain mRdSpliceFence and reset mPreActorDepth (never race on mRdSpliceFenceEvent off-thread!)
    mPendingWorldReset.store(true, std::memory_order_release);
    WorldResetCallback cb;
    void (*logFn)(const char*) = nullptr;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mResetDlssHistory         = true;
        mPendingResizeResetFrames = 6u;
        SetResizeResetFramesRemaining(6u);
        if (mStateTracker != nullptr) mStateTracker->RequestVolumetricReset();
        mCamera.InvalidateHistory();
        mSimplePtCam.InvalidateHistory();
        g_PendingCamQueue.clear();
        g_RdNeedsCamDrain.store(true, std::memory_order_release);
        g_HasLatchedGbufferCamera = false;
        mLastRgba16fToSrv         = nullptr;
        g_DeferredOpaqueDepths.clear();
        mFrameRes.colortex0       = nullptr;
        mFrameRes.colortex1       = nullptr;
        mFrameRes.colortex2       = nullptr;
        mFrameRes.colortex3       = nullptr;
        mFrameRes.colortex4       = nullptr;
        mFrameRes.colortex5       = nullptr;
        mFrameRes.colortex6       = nullptr;
        mFrameRes.colortex7       = nullptr;
        mFrameRes.depthtex0       = nullptr;
        mLastCpuPreDxrMs          = 0.0;
        mLastCpuDxrMs             = 0.0;
        mLastCpuPresentMs         = 0.0;
        cb                        = mWorldResetCb;
        logFn                     = mServices.logInfo;
    }
    core::FrameTelemetry::Instance().ResetPerFrameCpuTimers();
    g_WorldResetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    dxr::ActorGeometryCapture::Instance().ResetAllCaptures();
    RenderDragonFrontend::Instance().ResetTargets();
    SimpleGBufferFrontend::Instance().OnWorldReset(mRdSpliceFenceVal);
    core::SettingsStore::Instance().SetSimpleFancyModeDetected(false);
    if (cb) {
        cb();
    }
    const bool isMenuExit     = (reason != nullptr && std::strcmp(reason, "menu_exit") == 0);
    const bool isTeleportJump = (reason != nullptr && std::strcmp(reason, "teleport_jump") == 0);
    if (!isTeleportJump) {
        interop::InteropHost::Instance().NotifyWorldReset(
            isMenuExit ? -1 : core::SettingsStore::Instance().Telemetry().activeDimensionId
        );
    }
    if (logFn != nullptr) {
        char wbuf[192]{};
        std::snprintf(wbuf, sizeof(wbuf), "[WORLD_RESET] Cleared TLAS/SHaRC/voxel/actor state (%s%s)",
                      reason ? reason : "unknown", isTeleportJump ? "; preserved BedrockLOD" : "");
        logFn(wbuf);
    }
}


} // namespace vibrantpt::hook
