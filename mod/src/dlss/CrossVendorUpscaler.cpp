#include "dlss/CrossVendorUpscaler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vibrantpt::dlss {

namespace {

// ============================================================================
// Exact AMD FidelityFX SDK v2.4.0 (ffx_api v4.1.2 / FSR 3.1.6 + FSR 4.1.2) ABI
// Verified against Kits/FidelityFX/api/include/{ffx_api.h,ffx_api_types.h,dx12/ffx_api_dx12.h}
// and Kits/FidelityFX/upscalers/include/ffx_upscale.h
// ============================================================================
using FfxContext    = void*;
using FfxReturnCode = uint32_t;
using FfxStructType = uint64_t;
using FfxApiMessage = void (*)(uint32_t type, const wchar_t* message);

constexpr FfxReturnCode kFfxOk = 0u;
constexpr FfxStructType kFfxBackendDx12Create      = 0x00000002ull;
constexpr FfxStructType kFfxQueryProviderVersion   = 6ull;
constexpr FfxStructType kFfxUpscaleCreate          = 0x00010000ull;
constexpr FfxStructType kFfxUpscaleDispatch        = 0x00010001ull;
constexpr FfxStructType kFfxUpscaleQueryRenderRes  = 0x00010003ull;
constexpr FfxStructType kFfxUpscaleCreateVersion   = 0x0001000bull;
constexpr uint32_t      kFfxUpscalerVersion412     = (4u << 22) | (1u << 12) | 2u;

constexpr uint32_t kFfxFlagHdr          = 1u << 0;
constexpr uint32_t kFfxFlagDepthInv     = 1u << 3;
constexpr uint32_t kFfxFlagAutoExposure = 1u << 5;
constexpr uint32_t kFfxFlagDynRes       = 1u << 6;

constexpr uint32_t kFfxStateUav         = 1u << 1;
constexpr uint32_t kFfxStateComputeRead = 1u << 2;

constexpr uint32_t kFfxUsageReadOnly    = 0u;
constexpr uint32_t kFfxUsageUav         = 1u << 1;
constexpr uint32_t kFfxUsageDepthTarget = 1u << 2;
constexpr uint32_t kFfxUsageStencil     = 1u << 5;

constexpr uint32_t kFfxTypeTexture2D    = 2u;

struct FfxHeader {
    FfxStructType type;
    FfxHeader*    pNext;
};
struct FfxDims2D { uint32_t width; uint32_t height; };
struct FfxFloat2 { float x; float y; };

struct FfxResourceDesc {
    uint32_t type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipCount;
    uint32_t flags;
    uint32_t usage;
};
struct FfxResource {
    void*           resource;
    FfxResourceDesc description;
    uint32_t        state;
};

struct FfxCreateBackendDX12Desc {
    FfxHeader     header;
    ID3D12Device* device;
};
struct FfxCreateContextDescUpscale {
    FfxHeader     header;
    uint32_t      flags;
    FfxDims2D     maxRenderSize;
    FfxDims2D     maxUpscaleSize;
    FfxApiMessage fpMessage;
};
struct FfxCreateContextDescUpscaleVersion {
    FfxHeader header;
    uint32_t  version;
};
struct FfxQueryGetProviderVersion {
    FfxHeader   header;
    uint64_t    versionId;
    const char* versionName;
};
struct FfxQueryDescUpscaleRenderRes {
    FfxHeader header;
    uint32_t  displayWidth;
    uint32_t  displayHeight;
    uint32_t  qualityMode;
    uint32_t* pOutRenderWidth;
    uint32_t* pOutRenderHeight;
};
struct FfxDispatchDescUpscale {
    FfxHeader   header;
    void*       commandList;
    FfxResource color;
    FfxResource depth;
    FfxResource motionVectors;
    FfxResource exposure;
    FfxResource reactive;
    FfxResource transparencyAndComposition;
    FfxResource output;
    FfxFloat2   jitterOffset;
    FfxFloat2   motionVectorScale;
    FfxDims2D   renderSize;
    FfxDims2D   upscaleSize;
    bool        enableSharpening;
    float       sharpness;
    float       frameTimeDelta;
    float       preExposure;
    bool        reset;
    float       cameraNear;
    float       cameraFar;
    float       cameraFovAngleVertical;
    float       viewSpaceToMetersFactor;
    uint32_t    flags;
};

static_assert(sizeof(FfxHeader) == 16u, "FfxHeader ABI mismatch");
static_assert(sizeof(FfxResourceDesc) == 32u, "FfxResourceDesc ABI mismatch");
static_assert(sizeof(FfxResource) == 48u, "FfxResource ABI mismatch");

using PfnFfxCreateContext  = FfxReturnCode (*)(FfxContext*, FfxHeader*, const void*);
using PfnFfxDestroyContext = FfxReturnCode (*)(FfxContext*, const void*);
using PfnFfxQuery          = FfxReturnCode (*)(FfxContext*, FfxHeader*);
using PfnFfxDispatch       = FfxReturnCode (*)(FfxContext*, const FfxHeader*);

uint32_t DxgiToFfxFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 3u;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 4u;
    case DXGI_FORMAT_R32G32_FLOAT:       return 6u;
    case DXGI_FORMAT_R8G8B8A8_UNORM:     return 10u;
    case DXGI_FORMAT_R11G11B10_FLOAT:    return 16u;
    case DXGI_FORMAT_R16G16_FLOAT:       return 18u;
    case DXGI_FORMAT_R16_FLOAT:          return 21u;
    case DXGI_FORMAT_R8_UNORM:           return 25u;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return 28u; // FFX_API_SURFACE_FORMAT_R32_FLOAT
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return 8u;  // FFX_API_SURFACE_FORMAT_R32_UINT
    default:
        return 0u;
    }
}

FfxResource MakeFfxTex2D(ID3D12Resource* res, uint32_t state) noexcept {
    FfxResource out{};
    out.resource = res;
    out.state    = state;
    if (res == nullptr) return out;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    out.description.type     = kFfxTypeTexture2D;
    out.description.format   = DxgiToFfxFormat(d.Format);
    out.description.width    = static_cast<uint32_t>(d.Width);
    out.description.height   = d.Height;
    out.description.depth    = d.DepthOrArraySize;
    out.description.mipCount = d.MipLevels;
    out.description.flags    = 0u;
    if (d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        d.Format == DXGI_FORMAT_R24G8_TYPELESS || d.Format == DXGI_FORMAT_R32G8X24_TYPELESS) {
        out.description.usage = kFfxUsageDepthTarget | kFfxUsageStencil;
    } else if (d.Format == DXGI_FORMAT_D32_FLOAT || d.Format == DXGI_FORMAT_D16_UNORM ||
               (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) {
        out.description.usage = kFfxUsageDepthTarget;
    } else {
        out.description.usage = kFfxUsageReadOnly;
    }
    if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
        out.description.usage |= kFfxUsageUav;
    }
    return out;
}

// Maps sl::DLSSMode uint32 (0=Off,1=MaxPerf,2=Balanced,3=MaxQuality,4=UltraPerf,5=UltraQuality,6=DLAA)
uint32_t MapDlssModeToFsrQuality(uint32_t dlssMode) noexcept {
    switch (dlssMode) {
    case 4u: return 4u; // FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE (3.0x)
    case 1u: return 3u; // FFX_UPSCALE_QUALITY_MODE_PERFORMANCE       (2.0x)
    case 2u: return 2u; // FFX_UPSCALE_QUALITY_MODE_BALANCED          (1.7x)
    case 3u:
    case 5u: return 1u; // FFX_UPSCALE_QUALITY_MODE_QUALITY           (1.5x)
    case 6u:
    default: return 0u; // FFX_UPSCALE_QUALITY_MODE_NATIVEAA          (1.0x)
    }
}

// ============================================================================
// Exact Intel XeSS SDK v3.0.2 D3D12 C ABI
// Verified against inc/xess/xess.h & inc/xess/xess_d3d12.h
// ============================================================================
using XessContext = void*;
using XessResult  = int32_t;
constexpr XessResult kXessOk = 0;

constexpr uint32_t kXessFlagInvertedDepth = 1u << 1;
constexpr uint32_t kXessFlagAutoExposure  = 1u << 8;

#pragma pack(push, 8)
struct XessVersion { uint16_t major, minor, patch, reserved; };
struct Xess2D      { uint32_t x, y; };

struct XessD3D12InitParams {
    Xess2D                outputResolution;
    int32_t               qualitySetting;
    uint32_t              initFlags;
    uint32_t              creationNodeMask;
    uint32_t              visibleNodeMask;
    ID3D12Heap*           pTempBufferHeap;
    uint64_t              bufferHeapOffset;
    ID3D12Heap*           pTempTextureHeap;
    uint64_t              textureHeapOffset;
    ID3D12PipelineLibrary* pPipelineLibrary;
};

struct XessD3D12ExecuteParams {
    ID3D12Resource*       pColorTexture;
    ID3D12Resource*       pVelocityTexture;
    ID3D12Resource*       pDepthTexture;
    ID3D12Resource*       pExposureScaleTexture;
    ID3D12Resource*       pResponsivePixelMaskTexture;
    ID3D12Resource*       pOutputTexture;
    float                 jitterOffsetX;
    float                 jitterOffsetY;
    float                 exposureScale;
    uint32_t              resetHistory;
    uint32_t              inputWidth;
    uint32_t              inputHeight;
    Xess2D                inputColorBase;
    Xess2D                inputMotionVectorBase;
    Xess2D                inputDepthBase;
    Xess2D                inputResponsiveMaskBase;
    Xess2D                reserved0;
    Xess2D                outputColorBase;
    ID3D12DescriptorHeap* pDescriptorHeap;
    uint32_t              descriptorHeapOffset;
};
#pragma pack(pop)

using PfnXessD3D12CreateContext  = XessResult (*)(ID3D12Device*, XessContext*);
using PfnXessD3D12Init           = XessResult (*)(XessContext, const XessD3D12InitParams*);
using PfnXessD3D12Execute        = XessResult (*)(XessContext, ID3D12GraphicsCommandList*, const XessD3D12ExecuteParams*);
using PfnXessDestroyContext      = XessResult (*)(XessContext);
using PfnXessGetInputResolution  = XessResult (*)(XessContext, const Xess2D*, int32_t, Xess2D*);
using PfnXessSetVelocityScale    = XessResult (*)(XessContext, float, float);
using PfnXessGetVersion          = XessResult (*)(XessVersion*);

int32_t MapDlssModeToXeSSQuality(uint32_t dlssMode) noexcept {
    switch (dlssMode) {
    case 4u: return 100; // ULTRA_PERFORMANCE
    case 1u: return 101; // PERFORMANCE
    case 2u: return 102; // BALANCED
    case 3u: return 103; // QUALITY
    case 5u: return 104; // ULTRA_QUALITY
    case 6u:
    default: return 106; // AA (Native)
    }
}

std::wstring JoinDllPath(const std::wstring& dir, const wchar_t* dllName) {
    std::wstring p = dir;
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
    p += dllName;
    return p;
}

bool FileExistsW(const std::wstring& p) noexcept {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

void (*g_FfxLogFn)(const char*) = nullptr;

void FfxDiagMessageCallback(uint32_t type, const wchar_t* message) {
    if (g_FfxLogFn == nullptr || message == nullptr) return;
    char narrow[256]{};
    size_t j = 0u;
    for (size_t i = 0u; message[i] != L'\0' && j + 1u < sizeof(narrow); ++i) {
        const wchar_t wc = message[i];
        narrow[j++] = (wc >= 0x20 && wc < 0x7F) ? static_cast<char>(wc) : '?';
    }
    char buf[320]{};
    std::snprintf(buf, sizeof(buf), "[CROSS_UPSCALER] ffxMsg(type=%u): %s", type, narrow);
    g_FfxLogFn(buf);
}

void FallbackScaleRes(uint32_t dlssMode, uint32_t outW, uint32_t outH, uint32_t& rw, uint32_t& rh) noexcept {
    float s = 1.0f;
    switch (dlssMode) {
    case 4u: s = 3.0f; break;
    case 1u: s = 2.0f; break;
    case 2u: s = 1.7f; break;
    case 3u: s = 1.5f; break;
    case 5u: s = 1.3f; break;
    default: s = 1.0f; break;
    }
    rw = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outW) / s)));
    rh = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outH) / s)));
}

} // namespace

CrossVendorUpscaler::~CrossVendorUpscaler() {
    Shutdown();
}

const char* CrossVendorUpscaler::BackendName() const noexcept {
    switch (mBackend) {
    case CrossUpscalerBackend::Fsr:  return "AMD FSR";
    case CrossUpscalerBackend::XeSS: return "Intel XeSS";
    default:                         return "None";
    }
}

bool CrossVendorUpscaler::Initialize(const std::wstring& pluginDirectory, void (*logFn)(const char*)) {
    mPluginDir = pluginDirectory;
    if (logFn != nullptr) mLogFn = logFn;
    if (mPluginDir.empty()) return false;

    LARGE_INTEGER fq{};
    if (::QueryPerformanceFrequency(&fq) && fq.QuadPart > 0) {
        mQpcToMs = 1000.0 / static_cast<double>(fq.QuadPart);
    }

    // 1. Try AMD FidelityFX SDK v2.4.0 (ffx_api -> FSR 4.1.2 INT8 / FSR 3.1.6)
    const std::wstring fsrLoader = JoinDllPath(mPluginDir, L"amd_fidelityfx_loader_dx12.dll");
    const std::wstring fsrUp     = JoinDllPath(mPluginDir, L"amd_fidelityfx_upscaler_dx12.dll");
    if (FileExistsW(fsrLoader) && FileExistsW(fsrUp)) {
        // Pre-load the upscaler provider DLL from VibrantPT/ so ffx_api loader's internal LoadLibraryW finds it under Wine
        mFsrUpscalerMod = ::LoadLibraryExW(
            fsrUp.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        mFsrLoaderMod = ::LoadLibraryExW(
            fsrLoader.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mFsrLoaderMod != nullptr) {
            mFnFfxCreate   = reinterpret_cast<void*>(::GetProcAddress(mFsrLoaderMod, "ffxCreateContext"));
            mFnFfxDestroy  = reinterpret_cast<void*>(::GetProcAddress(mFsrLoaderMod, "ffxDestroyContext"));
            mFnFfxQuery    = reinterpret_cast<void*>(::GetProcAddress(mFsrLoaderMod, "ffxQuery"));
            mFnFfxDispatch = reinterpret_cast<void*>(::GetProcAddress(mFsrLoaderMod, "ffxDispatch"));
            if (mFnFfxCreate && mFnFfxDestroy && mFnFfxQuery && mFnFfxDispatch) {
                if (mLogFn) mLogFn("[CROSS_UPSCALER] Loaded amd_fidelityfx_loader_dx12.dll (ffx_api ready)");
            } else {
                ::FreeLibrary(mFsrLoaderMod);
                mFsrLoaderMod = nullptr;
            }
        }
    }

    // 2. Also probe Intel XeSS 3.0.2 (libxess.dll DP4a ML fallback)
    const std::wstring xessDll = JoinDllPath(mPluginDir, L"libxess.dll");
    if (FileExistsW(xessDll)) {
        mXeSSMod = ::LoadLibraryExW(
            xessDll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mXeSSMod != nullptr) {
            mFnXessCreate      = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessD3D12CreateContext"));
            mFnXessInit        = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessD3D12Init"));
            mFnXessExecute     = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessD3D12Execute"));
            mFnXessDestroy     = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessDestroyContext"));
            mFnXessGetInputRes = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessGetInputResolution"));
            mFnXessSetVelScale = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessSetVelocityScale"));
            mFnXessGetVersion  = reinterpret_cast<void*>(::GetProcAddress(mXeSSMod, "xessGetVersion"));
            if (mFnXessCreate && mFnXessInit && mFnXessExecute && mFnXessDestroy) {
                if (mLogFn) mLogFn("[CROSS_UPSCALER] Loaded libxess.dll (XeSS DP4a ready)");
            } else {
                ::FreeLibrary(mXeSSMod);
                mXeSSMod = nullptr;
            }
        }
    }

    return (mFsrLoaderMod != nullptr) || (mXeSSMod != nullptr);
}

bool CrossVendorUpscaler::AttachD3D12Device(ID3D12Device* device, IDXGIAdapter* /*adapter*/) {
    if (device == nullptr) return false;
    mDevice = device;

    // Prefer AMD FSR (ffx_api: auto-selects FSR 4.1.2 INT8 or FSR 3.1.6 for the GPU)
    if (mFsrLoaderMod != nullptr) {
        if (EnsureFsrContext(1280u, 800u, 1280u, 800u, true)) {
            mBackend   = CrossUpscalerBackend::Fsr;
            mSupported = true;
            if (mLogFn) {
                char buf[192]{};
                std::snprintf(buf, sizeof(buf), "[CROSS_UPSCALER] Attached AMD FSR (provider=%s)", mProviderVer.c_str());
                mLogFn(buf);
            }
            return true;
        }
        if (mLogFn) {
            char buf[192]{};
            std::snprintf(buf, sizeof(buf), "[CROSS_UPSCALER] AMD FSR attach failed: step=%s rc=%d (upMod=%d)",
                          mLastErrorStep, mLastErrorCode, mFsrUpscalerMod != nullptr ? 1 : 0);
            mLogFn(buf);
        }
    }

    // Fallback to Intel XeSS 3.0.2 DP4a ML
    if (mXeSSMod != nullptr) {
        auto fnCreate = reinterpret_cast<PfnXessD3D12CreateContext>(mFnXessCreate);
        XessContext ctx = nullptr;
        const XessResult xr = fnCreate(device, &ctx);
        if (xr == kXessOk && ctx != nullptr) {
            mXeSSCtx   = ctx;
            mBackend   = CrossUpscalerBackend::XeSS;
            mSupported = true;
            if (mFnXessGetVersion) {
                XessVersion v{};
                if (reinterpret_cast<PfnXessGetVersion>(mFnXessGetVersion)(&v) == kXessOk) {
                    char vb[48]{};
                    std::snprintf(vb, sizeof(vb), "%u.%u.%u", v.major, v.minor, v.patch);
                    mProviderVer = vb;
                }
            }
            if (mLogFn) {
                char buf[192]{};
                std::snprintf(buf, sizeof(buf), "[CROSS_UPSCALER] Attached Intel XeSS DP4a (version=%s)", mProviderVer.c_str());
                mLogFn(buf);
            }
            return true;
        }
        mLastErrorStep = "xessCreateContext";
        mLastErrorCode = xr;
        if (mLogFn) {
            char buf[160]{};
            std::snprintf(buf, sizeof(buf), "[CROSS_UPSCALER] Intel XeSS attach failed: xessD3D12CreateContext xr=%d", xr);
            mLogFn(buf);
        }
    }

    return false;
}

bool CrossVendorUpscaler::EnsureFsrContext(
    uint32_t maxRenderW, uint32_t maxRenderH, uint32_t outW, uint32_t outH, bool depthInverted
) {
    if (mDevice == nullptr || mFnFfxCreate == nullptr || mFnFfxDestroy == nullptr) return false;
    if (mFsrCtx != nullptr &&
        mCtxOutW == outW && mCtxOutH == outH &&
        mCtxMaxRenderW >= maxRenderW && mCtxMaxRenderH >= maxRenderH &&
        mCtxDepthInverted == depthInverted) {
        return true;
    }
    if (mFsrCtx != nullptr) {
        reinterpret_cast<PfnFfxDestroyContext>(mFnFfxDestroy)(&mFsrCtx, nullptr);
        mFsrCtx = nullptr;
    }

    FfxCreateContextDescUpscaleVersion verDesc{};
    verDesc.header.type  = kFfxUpscaleCreateVersion;
    verDesc.header.pNext = nullptr;
    verDesc.version      = kFfxUpscalerVersion412;

    FfxCreateBackendDX12Desc beDesc{};
    beDesc.header.type  = kFfxBackendDx12Create;
    beDesc.header.pNext = &verDesc.header;
    beDesc.device       = mDevice;

    FfxCreateContextDescUpscale upDesc{};
    upDesc.header.type    = kFfxUpscaleCreate;
    upDesc.header.pNext   = &beDesc.header;
    upDesc.flags          = kFfxFlagHdr | kFfxFlagAutoExposure | kFfxFlagDynRes |
                            (depthInverted ? kFfxFlagDepthInv : 0u);
    g_FfxLogFn            = mLogFn;
    upDesc.maxRenderSize  = { std::max(maxRenderW, outW), std::max(maxRenderH, outH) };
    upDesc.maxUpscaleSize = { outW, outH };
    upDesc.fpMessage      = &FfxDiagMessageCallback;

    FfxReturnCode rc = reinterpret_cast<PfnFfxCreateContext>(mFnFfxCreate)(&mFsrCtx, &upDesc.header, nullptr);
    if (rc != kFfxOk && mFsrCtx == nullptr) {
        // Fallback without version extension header in case provider rejects 0x1000b
        beDesc.header.pNext = nullptr;
        rc = reinterpret_cast<PfnFfxCreateContext>(mFnFfxCreate)(&mFsrCtx, &upDesc.header, nullptr);
    }
    if (rc != kFfxOk || mFsrCtx == nullptr) {
        mLastErrorStep = "ffxCreateContext";
        mLastErrorCode = static_cast<int>(rc);
        mFsrCtx        = nullptr;
        return false;
    }

    mCtxOutW          = outW;
    mCtxOutH          = outH;
    mCtxMaxRenderW    = upDesc.maxRenderSize.width;
    mCtxMaxRenderH    = upDesc.maxRenderSize.height;
    mCtxDepthInverted = depthInverted;

    if (mFnFfxQuery != nullptr) {
        FfxQueryGetProviderVersion qv{};
        qv.header.type = kFfxQueryProviderVersion;
        if (reinterpret_cast<PfnFfxQuery>(mFnFfxQuery)(&mFsrCtx, &qv.header) == kFfxOk && qv.versionName != nullptr) {
            mProviderVer = qv.versionName;
        }
    }
    return true;
}

bool CrossVendorUpscaler::EnsureXeSSContext(uint32_t outW, uint32_t outH, uint32_t dlssModeVal, bool depthInverted) {
    if (mDevice == nullptr || mXeSSCtx == nullptr || mFnXessInit == nullptr) return false;
    const uint32_t q = static_cast<uint32_t>(MapDlssModeToXeSSQuality(dlssModeVal));
    if (mCtxOutW == outW && mCtxOutH == outH && mCtxQualityMode == q && mCtxDepthInverted == depthInverted) {
        return true;
    }

    XessD3D12InitParams ip{};
    ip.outputResolution = { outW, outH };
    ip.qualitySetting   = static_cast<int32_t>(q);
    ip.initFlags        = kXessFlagAutoExposure | (depthInverted ? kXessFlagInvertedDepth : 0u);
    const XessResult xr = reinterpret_cast<PfnXessD3D12Init>(mFnXessInit)(mXeSSCtx, &ip);
    if (xr != kXessOk) {
        mLastErrorStep = "xessD3D12Init";
        mLastErrorCode = xr;
        return false;
    }
    mCtxOutW          = outW;
    mCtxOutH          = outH;
    mCtxQualityMode   = q;
    mCtxDepthInverted = depthInverted;
    return true;
}

void CrossVendorUpscaler::QueryOptimalSettings(
    uint32_t dlssModeVal, uint32_t outputWidth, uint32_t outputHeight,
    uint32_t& outRenderWidth, uint32_t& outRenderHeight
) const {
    if (outputWidth == 0u || outputHeight == 0u) {
        outRenderWidth = 0u; outRenderHeight = 0u; return;
    }
    if (mBackend == CrossUpscalerBackend::Fsr && mFnFfxQuery != nullptr) {
        uint32_t rw = 0u, rh = 0u;
        FfxQueryDescUpscaleRenderRes q{};
        q.header.type      = kFfxUpscaleQueryRenderRes;
        q.displayWidth     = outputWidth;
        q.displayHeight    = outputHeight;
        q.qualityMode      = MapDlssModeToFsrQuality(dlssModeVal);
        q.pOutRenderWidth  = &rw;
        q.pOutRenderHeight = &rh;
        FfxContext ctxCopy = mFsrCtx;
        if (reinterpret_cast<PfnFfxQuery>(mFnFfxQuery)(&ctxCopy, &q.header) == kFfxOk && rw >= 320u && rh >= 180u) {
            outRenderWidth = rw; outRenderHeight = rh; return;
        }
    } else if (mBackend == CrossUpscalerBackend::XeSS && mXeSSCtx != nullptr && mFnXessGetInputRes != nullptr) {
        Xess2D outRes{ outputWidth, outputHeight };
        Xess2D inRes{};
        if (reinterpret_cast<PfnXessGetInputResolution>(mFnXessGetInputRes)(
                mXeSSCtx, &outRes, MapDlssModeToXeSSQuality(dlssModeVal), &inRes) == kXessOk &&
            inRes.x >= 320u && inRes.y >= 180u) {
            outRenderWidth = inRes.x; outRenderHeight = inRes.y; return;
        }
    }
    FallbackScaleRes(dlssModeVal, outputWidth, outputHeight, outRenderWidth, outRenderHeight);
}

bool CrossVendorUpscaler::Evaluate(
    ID3D12GraphicsCommandList*          cmdList,
    const abi::VibrantPtFrameResources& frameRes,
    const camera::CameraHistoryTracker& cam,
    const camera::JitterSample&         jitter,
    uint32_t                            /*frameIndex*/,
    bool                                resetHistory,
    uint32_t                            dlssModeVal
) {
    mLastErrorStep = "ok";
    mLastErrorCode = 0;
    if (!mSupported || cmdList == nullptr || !frameRes.IsComplete()) {
        mLastErrorStep = "not_ready";
        return false;
    }

    float deltaMs = 16.67f;
    LARGE_INTEGER nowQpc{};
    if (::QueryPerformanceCounter(&nowQpc) && mQpcToMs > 0.0) {
        if (mLastQpc > 0) {
            deltaMs = std::clamp(static_cast<float>(static_cast<double>(nowQpc.QuadPart - mLastQpc) * mQpcToMs), 1.0f, 100.0f);
        }
        mLastQpc = nowQpc.QuadPart;
    }

    const bool depthInv = cam.IsDepthInverted();
    const bool doReset  = resetHistory || !cam.HasPrevFrame();

    if (mBackend == CrossUpscalerBackend::Fsr) {
        if (!EnsureFsrContext(frameRes.renderWidth, frameRes.renderHeight, frameRes.outputWidth, frameRes.outputHeight, depthInv)) {
            return false;
        }
        FfxDispatchDescUpscale dd{};
        dd.header.type             = kFfxUpscaleDispatch;
        dd.commandList             = cmdList;
        dd.color                   = MakeFfxTex2D(frameRes.colortex0, kFfxStateComputeRead);
        dd.depth                   = MakeFfxTex2D(frameRes.depthtex0, kFfxStateComputeRead);
        dd.motionVectors           = MakeFfxTex2D(frameRes.colortex4, kFfxStateComputeRead);
        dd.output                  = MakeFfxTex2D(frameRes.colortex5, kFfxStateUav);
        dd.jitterOffset            = { -jitter.xPx, -jitter.yPx };
        dd.motionVectorScale       = { static_cast<float>(frameRes.renderWidth), static_cast<float>(frameRes.renderHeight) };
        dd.renderSize              = { frameRes.renderWidth, frameRes.renderHeight };
        dd.upscaleSize             = { frameRes.outputWidth, frameRes.outputHeight };
        dd.enableSharpening        = false;
        dd.sharpness               = 0.0f;
        dd.frameTimeDelta          = deltaMs;
        dd.preExposure             = 1.0f;
        dd.reset                   = doReset;
        dd.cameraNear              = std::max(cam.NearPlane(), 0.05f);
        dd.cameraFar               = std::max(cam.FarPlane(), dd.cameraNear + 1.0f);
        dd.cameraFovAngleVertical  = std::clamp(cam.FovRadians(), 0.2f, 2.8f);
        dd.viewSpaceToMetersFactor = 1.0f;
        dd.flags                   = 0u;

        const FfxReturnCode rc = reinterpret_cast<PfnFfxDispatch>(mFnFfxDispatch)(&mFsrCtx, &dd.header);
        if (rc != kFfxOk) {
            mLastErrorStep = "ffxDispatch";
            mLastErrorCode = static_cast<int>(rc);
            static uint32_t sLoggedErr = 0u;
            if (mLogFn && sLoggedErr < 4u) {
                ++sLoggedErr;
                char eb[192]{};
                std::snprintf(eb, sizeof(eb), "[CROSS_UPSCALER] ffxDispatch failed rc=%u (%ux%u->%ux%u)",
                              rc, frameRes.renderWidth, frameRes.renderHeight, frameRes.outputWidth, frameRes.outputHeight);
                mLogFn(eb);
            }
            return false;
        }
        return true;
    }

    if (mBackend == CrossUpscalerBackend::XeSS) {
        if (!EnsureXeSSContext(frameRes.outputWidth, frameRes.outputHeight, dlssModeVal, depthInv)) {
            return false;
        }
        if (mFnXessSetVelScale != nullptr) {
            reinterpret_cast<PfnXessSetVelocityScale>(mFnXessSetVelScale)(
                mXeSSCtx, static_cast<float>(frameRes.renderWidth), static_cast<float>(frameRes.renderHeight));
        }
        XessD3D12ExecuteParams ep{};
        ep.pColorTexture    = frameRes.colortex0;
        ep.pVelocityTexture = frameRes.colortex4;
        ep.pDepthTexture    = frameRes.depthtex0;
        ep.pOutputTexture   = frameRes.colortex5;
        ep.jitterOffsetX    = -jitter.xPx;
        ep.jitterOffsetY    = -jitter.yPx;
        ep.exposureScale    = 1.0f;
        ep.resetHistory     = doReset ? 1u : 0u;
        ep.inputWidth       = frameRes.renderWidth;
        ep.inputHeight      = frameRes.renderHeight;
        const XessResult xr = reinterpret_cast<PfnXessD3D12Execute>(mFnXessExecute)(mXeSSCtx, cmdList, &ep);
        if (xr != kXessOk) {
            mLastErrorStep = "xessD3D12Execute";
            mLastErrorCode = xr;
            return false;
        }
        return true;
    }

    return false;
}

void CrossVendorUpscaler::FreeViewportResources() {
    if (mFsrCtx != nullptr && mFnFfxDestroy != nullptr) {
        reinterpret_cast<PfnFfxDestroyContext>(mFnFfxDestroy)(&mFsrCtx, nullptr);
        mFsrCtx = nullptr;
    }
    mCtxOutW = 0u;
    mCtxOutH = 0u;
    mCtxMaxRenderW = 0u;
    mCtxMaxRenderH = 0u;
    mCtxQualityMode = 0u;
}

void CrossVendorUpscaler::Shutdown() {
    // Avoid touching destroyed D3D12 device state during process termination
    mFsrCtx       = nullptr;
    mXeSSCtx      = nullptr;
    mDevice       = nullptr;
    mSupported    = false;
    mBackend      = CrossUpscalerBackend::None;
    mFsrUpscalerMod = nullptr;
    mFsrLoaderMod   = nullptr;
    mXeSSMod        = nullptr;
}

} // namespace vibrantpt::dlss
