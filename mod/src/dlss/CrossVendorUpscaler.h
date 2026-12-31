#pragma once

#include "ContractABI.h"
#include "camera/HaltonJitter.h"

#include <cstdint>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <string>

namespace vibrantpt::dlss {

enum class CrossUpscalerBackend : uint8_t {
    None = 0u,
    Fsr  = 1u, // AMD FidelityFX SDK v2.4.0 (FSR 3.1.6 / FSR 4.1.2 INT8 via ffx_api)
    XeSS = 2u, // Intel XeSS SDK v3.0.2 (DP4a ML via libxess.dll)
};

/// Dynamic-load cross-vendor temporal upscaler for AMD/Intel/Steam Deck GPUs.
/// Zero hard DLL imports: loads amd_fidelityfx_loader_dx12.dll or libxess.dll
/// from VibrantPT's mod directory outside Windows Loader Lock.
class CrossVendorUpscaler {
public:
    CrossVendorUpscaler() = default;
    ~CrossVendorUpscaler();

    CrossVendorUpscaler(const CrossVendorUpscaler&)            = delete;
    CrossVendorUpscaler& operator=(const CrossVendorUpscaler&) = delete;

    bool Initialize(const std::wstring& pluginDirectory, void (*logFn)(const char*) = nullptr);
    bool AttachD3D12Device(ID3D12Device* device, IDXGIAdapter* adapter);

    void QueryOptimalSettings(
        uint32_t  dlssModeVal,
        uint32_t  outputWidth,
        uint32_t  outputHeight,
        uint32_t& outRenderWidth,
        uint32_t& outRenderHeight
    ) const;

    bool Evaluate(
        ID3D12GraphicsCommandList*          cmdList,
        const abi::VibrantPtFrameResources& frameRes,
        const camera::CameraHistoryTracker& cam,
        const camera::JitterSample&         jitter,
        uint32_t                            frameIndex,
        bool                                resetHistory,
        uint32_t                            dlssModeVal
    );

    void FreeViewportResources();
    void Shutdown();

    [[nodiscard]] bool                 IsSupported() const noexcept { return mSupported; }
    [[nodiscard]] CrossUpscalerBackend Backend() const noexcept { return mBackend; }
    [[nodiscard]] const char*          BackendName() const noexcept;
    [[nodiscard]] const char*          ProviderVersion() const noexcept { return mProviderVer.c_str(); }
    [[nodiscard]] const char*          LastErrorStep() const noexcept { return mLastErrorStep; }
    [[nodiscard]] int                  LastErrorCode() const noexcept { return mLastErrorCode; }

private:
    bool EnsureFsrContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t outW, uint32_t outH, bool depthInverted);
    bool EnsureXeSSContext(uint32_t outW, uint32_t outH, uint32_t dlssModeVal, bool depthInverted);

    std::wstring         mPluginDir;
    void               (*mLogFn)(const char*) = nullptr;
    ID3D12Device*        mDevice              = nullptr;
    CrossUpscalerBackend mBackend             = CrossUpscalerBackend::None;
    bool                 mSupported           = false;
    std::string          mProviderVer         = "none";
    const char*          mLastErrorStep       = "none";
    int                  mLastErrorCode       = 0;

    // Cached context dimensions/flags
    uint32_t mCtxOutW          = 0u;
    uint32_t mCtxOutH          = 0u;
    uint32_t mCtxMaxRenderW    = 0u;
    uint32_t mCtxMaxRenderH    = 0u;
    uint32_t mCtxQualityMode   = 0u;
    bool     mCtxDepthInverted = false;
    int64_t  mLastQpc          = 0;
    double   mQpcToMs          = 0.0;

    // AMD FidelityFX ffx_api dynamic handles
    HMODULE mFsrUpscalerMod = nullptr;
    HMODULE mFsrLoaderMod   = nullptr;
    void*   mFsrCtx       = nullptr;
    void*   mFnFfxCreate  = nullptr;
    void*   mFnFfxDestroy = nullptr;
    void*   mFnFfxQuery   = nullptr;
    void*   mFnFfxDispatch= nullptr;

    // Intel XeSS 3.0.2 dynamic handles
    HMODULE mXeSSMod            = nullptr;
    void*   mXeSSCtx            = nullptr;
    void*   mFnXessCreate       = nullptr;
    void*   mFnXessInit         = nullptr;
    void*   mFnXessExecute      = nullptr;
    void*   mFnXessDestroy      = nullptr;
    void*   mFnXessGetInputRes  = nullptr;
    void*   mFnXessSetVelScale  = nullptr;
    void*   mFnXessGetVersion   = nullptr;
};

} // namespace vibrantpt::dlss
