#include "hook/SimpleGBufferFrontend.h"
#include "dxr/ActorGeometryCapture.h"
#include "terrain/TerrainAtlasCapture.h"
#include "hook/RenderDragonFrontend.h"
#include "core/AsyncLogger.h"
#include "core/SettingsStore.h"

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "dxr/ActorGbufVSDXIL.h"
#include "dxr/ActorGbufPSDXIL.h"
#include "dxr/TerrainDepthBlitVSDXIL.h"
#include "dxr/TerrainSimpleCompPSDXIL.h"
#include "dxr/TerrainSimplePtCompPSDXIL.h"
#include "dxr/TerrainSimplePtCompMsaaPSDXIL.h"
#include "dxr/SimpleGbufDownsampleDXIL.h"
#define VPT_HAS_ACTOR_GBUF_VS_DXIL 1
#define VPT_HAS_ACTOR_GBUF_PS_DXIL 1

namespace vibrantpt::hook {
namespace {

struct alignas(16) ActorFrameCBData {
    float    jitteredViewProj[16];
    float    unjitteredViewProj[16];
    float    prevViewProj[16];
    float    cameraPos[4];
    float    prevCameraPos[4];
    uint32_t renderSize[2];
    uint32_t hasAlbedoAtlas;
    uint32_t hasMersAtlas;
    uint32_t hasNormalAtlas;
    uint32_t frameIndex;
    float    normalMapStrength;
    float    cutoutAlphaRef;
};
static_assert(sizeof(ActorFrameCBData) == 256u, "ActorFrameCBData must match terrain_render.hlsl (256 B)");

bool CreateTex2D(
    ID3D12Device*                           device,
    uint32_t                                width,
    uint32_t                                height,
    DXGI_FORMAT                             format,
    D3D12_RESOURCE_FLAGS                    flags,
    D3D12_RESOURCE_STATES                   initState,
    const D3D12_CLEAR_VALUE*                clearVal,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes
) noexcept {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width            = width;
    rd.Height           = height;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.Format           = format;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags            = flags;

    return SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initState, clearVal,
        IID_PPV_ARGS(outRes.ReleaseAndGetAddressOf())
    ));
}

bool CreateUploadBuf(
    ID3D12Device*                           device,
    uint64_t                                sizeBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf,
    uint8_t**                               outMapped
) noexcept {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = sizeBytes;
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (FAILED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(outBuf.ReleaseAndGetAddressOf())))) {
        return false;
    }
    D3D12_RANGE noRead{ 0u, 0u };
    void* ptr = nullptr;
    if (FAILED(outBuf->Map(0u, &noRead, &ptr)) || ptr == nullptr) {
        outBuf.Reset();
        return false;
    }
    *outMapped = static_cast<uint8_t*>(ptr);
    return true;
}

void ApplyJitterToProjRowMajor(const float src[16], float jitterX, float jitterY, uint32_t w, uint32_t h, float dst[16]) noexcept {
    std::memcpy(dst, src, sizeof(float) * 16u);
    if (w > 0u && h > 0u) {
        const float jx = (2.0f * jitterX) / static_cast<float>(w);
        const float jy = (-2.0f * jitterY) / static_cast<float>(h);
        dst[0]  += src[3]  * jx; dst[1]  += src[3]  * jy;
        dst[4]  += src[7]  * jx; dst[5]  += src[7]  * jy;
        dst[8]  += src[11] * jx; dst[9]  += src[11] * jy;
        dst[12] += src[15] * jx; dst[13] += src[15] * jy;
    }
}

const BedrockHostApiV3* QueryHostApiV3() noexcept {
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
}

} // namespace

SimpleGBufferFrontend& SimpleGBufferFrontend::Instance() noexcept {
    static SimpleGBufferFrontend sInstance;
    return sInstance;
}

bool SimpleGBufferFrontend::IsEnvOptInEnabled() noexcept {
    static const bool sOptIn = []() noexcept {
        char buf[16]{};
        const DWORD n = ::GetEnvironmentVariableA("VIBRANTPT_SIMPLE_FRONTEND", buf, sizeof(buf));
        return (n > 0u && buf[0] == '1');
    }();
    return sOptIn;
}

bool SimpleGBufferFrontend::Initialize(ID3D12Device* device, uint32_t initialWidth, uint32_t initialHeight) noexcept {
    if (device == nullptr) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    if (mInitialized.load(std::memory_order_acquire) && mDevice.Get() == device) {
        if (initialWidth > 0u && initialHeight > 0u && (initialWidth != mWidth || initialHeight != mHeight)) {
            EnsureRenderTargetsLocked(initialWidth, initialHeight);
        }
        return true;
    }

    mDevice    = device;
    mRtvInc    = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    mDsvInc    = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    mCbvSrvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = 9u; // 0..5 core MRTs+HDR, 6=simpleColor scratch, 7=mTransC6, 8=mTransC7
    if (FAILED(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(mRtvHeap.ReleaseAndGetAddressOf())))) {
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
    dsvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvDesc.NumDescriptors = 4u; // 0=mDepthD32f, 1=mojang scratch, 2=mTransDepthD32f, 3=mWeatherDepthD32f
    if (FAILED(device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(mDsvHeap.ReleaseAndGetAddressOf())))) {
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = kFrameSlots * 5u; // kFrameSlots actor SRVs + kFrameSlots * 4 composite SRVs
    srvDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(mActorSrvHeap.ReleaseAndGetAddressOf())))) {
        return false;
    }

    if (!terrain::TerrainAtlasCapture::Instance().Initialize(device)) {
        core::AsyncLogger::Instance().LogCalibration("[SimpleFrontend] WARN: TerrainAtlasCapture init failed");
    }

    if (!mGpuTerrain.Initialize(device)) {
        core::AsyncLogger::Instance().LogCalibration("[SimpleFrontend] ERROR: GpuDrivenTerrain init failed");
        return false;
    }

    if (!CreateActorPipeline(device)) {
        core::AsyncLogger::Instance().LogCalibration("[SimpleFrontend] WARN: Actor G-buffer PSO unavailable; terrain-only mode");
    }
    if (!CreateSimpleCompPipeline(device)) {
        core::AsyncLogger::Instance().LogCalibration("[SimpleFrontend] WARN: Simple terrain composite PSO unavailable");
    }
    if (!CreateDownsamplePipeline(device)) {
        core::AsyncLogger::Instance().LogCalibration("[SimpleFrontend] WARN: Native-4K G-buffer downsample PSO unavailable");
    }

    if (initialWidth > 0u && initialHeight > 0u) {
        EnsureRenderTargetsLocked(initialWidth, initialHeight);
    }

    mInitialized.store(true, std::memory_order_release);
    if (IsEnvOptInEnabled()) {
        mEnabled.store(true, std::memory_order_release);
        SyncHostTerrainSkipFlag(true);
    }

    char msg[224]{};
    std::snprintf(
        msg, sizeof(msg),
        "[SimpleFrontend] Initialized (pipelinesReady=%d transPso=%d actorPso=%d optIn=%d)",
        mGpuTerrain.ArePipelinesReady() ? 1 : 0,
        mGpuTerrain.HasTranslucentPipeline() ? 1 : 0,
        (mActorPso != nullptr) ? 1 : 0,
        mEnabled.load(std::memory_order_relaxed) ? 1 : 0
    );
    core::AsyncLogger::Instance().LogCalibration(msg);
    return true;
}

void SimpleGBufferFrontend::Shutdown() noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    SyncHostTerrainSkipFlag(false);
    mEnabled.store(false, std::memory_order_release);
    mInitialized.store(false, std::memory_order_release);

    DestroyRenderTargets();
    {
        std::lock_guard<std::mutex> wlk(mWeatherMutex);
        mWeatherDrawsByList.clear();
    }
    for (uint32_t i = 0u; i < kFrameSlots; ++i) {
        mBoundActorTextures[i].clear();
        if (mActorVbUpload[i] != nullptr) { mActorVbUpload[i]->Unmap(0u, nullptr); mActorVbUpload[i].Reset(); }
        if (mActorCbUpload[i] != nullptr) { mActorCbUpload[i]->Unmap(0u, nullptr); mActorCbUpload[i].Reset(); }
        if (mDownsampleCbUpload[i] != nullptr) { mDownsampleCbUpload[i]->Unmap(0u, nullptr); mDownsampleCbUpload[i].Reset(); }
        mActorVbMapped[i] = nullptr;
        mActorCbMapped[i] = nullptr;
        mDownsampleCbMapped[i] = nullptr;
    }
    mDownsamplePso.Reset();
    mDownsampleRootSig.Reset();
    mDownsampleHeap.Reset();
    mSimpleCompPsos.clear();
    mSimpleCompRootSig.Reset();
    mActorPso.Reset();
    mActorRootSig.Reset();
    mActorTexSrvHeap.Reset();
    mActorDummyWhiteTex.Reset();
    mActorDummyZeroTex.Reset();
    mActorDummyFragCb.Reset();
    mActorSrvHeap.Reset();
    mDsvHeap.Reset();
    mRtvHeap.Reset();
    mGpuTerrain.Shutdown();
    mDevice.Reset();
    std::memset(&mFrameRes, 0, sizeof(mFrameRes));
}

bool SimpleGBufferFrontend::CreateActorPipeline(ID3D12Device* device) noexcept {
#if VPT_HAS_ACTOR_GBUF_VS_DXIL && VPT_HAS_ACTOR_GBUF_PS_DXIL
    D3D12_DESCRIPTOR_RANGE texRange{};
    texRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    texRange.NumDescriptors                    = 2u; // t0=g_ActorAlbedoTex, t1=g_ActorSecondaryTex
    texRange.BaseShaderRegister                = 0u;
    texRange.RegisterSpace                     = 2u;
    texRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].Descriptor.RegisterSpace  = 0u; // b0, space0 (TerrainFrameCB)
    params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0u;
    params[1].Descriptor.RegisterSpace  = 1u; // t0, space1 (g_ActorVerts — direct GPU buffer!)
    params[1].ShaderVisibility          = D3D12_SHADER_VISIBILITY_VERTEX;

    params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1u;
    params[2].DescriptorTable.pDescriptorRanges   = &texRange;
    params[2].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

    params[3].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[3].Constants.ShaderRegister = 1u;
    params[3].Constants.RegisterSpace  = 1u; // b1, space1 (ActorBatchCB)
    params[3].Constants.Num32BitValues = 4u;
    params[3].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

    params[4].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[4].Descriptor.ShaderRegister = 2u;
    params[4].Descriptor.RegisterSpace  = 1u; // b2, space1 (MojangActorFragCB — live FragmentUniforms cb1!)
    params[4].ShaderVisibility          = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samps[2]{};
    samps[0].Filter           = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samps[0].AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].MaxLOD           = D3D12_FLOAT32_MAX;
    samps[0].ShaderRegister   = 0u;
    samps[0].RegisterSpace    = 0u;
    samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    samps[1]                  = samps[0];
    samps[1].Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samps[1].ShaderRegister   = 1u;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters     = 5u;
    rsDesc.pParameters       = params;
    rsDesc.NumStaticSamplers = 2u;
    rsDesc.pStaticSamplers   = samps;
    rsDesc.Flags             = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) {
        return false;
    }
    if (FAILED(device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                           IID_PPV_ARGS(mActorRootSig.ReleaseAndGetAddressOf())))) {
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature        = mActorRootSig.Get();
    pso.VS                    = D3D12_SHADER_BYTECODE{ kActorGbufVSDXIL, sizeof(kActorGbufVSDXIL) };
    pso.PS                    = D3D12_SHADER_BYTECODE{ kActorGbufPSDXIL, sizeof(kActorGbufPSDXIL) };
    pso.SampleMask            = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.SampleDesc.Count      = 1u;

    pso.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode        = D3D12_CULL_MODE_NONE; // Entities/banners may be two-sided
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.DepthStencilState.DepthEnable    = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // Reverse-Z

    for (UINT i = 0u; i < 5u; ++i) {
        pso.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    pso.NumRenderTargets = 5u;
    pso.RTVFormats[0]    = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.RTVFormats[1]    = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.RTVFormats[2]    = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pso.RTVFormats[3]    = DXGI_FORMAT_R16G16_FLOAT;
    pso.RTVFormats[4]    = DXGI_FORMAT_R16G16B16A16_UINT;
    pso.DSVFormat        = DXGI_FORMAT_D32_FLOAT;

    if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(mActorPso.ReleaseAndGetAddressOf())))) {
        mActorRootSig.Reset();
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC texHeapDesc{};
    texHeapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    texHeapDesc.NumDescriptors = kFrameSlots * kMaxActorTexBatches * 2u; // 2 SRVs (t0 + t1) per batch
    texHeapDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&texHeapDesc, IID_PPV_ARGS(mActorTexSrvHeap.ReleaseAndGetAddressOf())))) {
        mActorPso.Reset();
        mActorRootSig.Reset();
        return false;
    }

    // 1x1 dummy textures + 512-byte zeroed fallback FragmentUniforms CBV
    CreateTex2D(device, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, mActorDummyWhiteTex);
    CreateTex2D(device, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, mActorDummyZeroTex);
    uint8_t* dummyCbMapped = nullptr;
    if (CreateUploadBuf(device, 512ull, mActorDummyFragCb, &dummyCbMapped) && dummyCbMapped != nullptr) {
        std::memset(dummyCbMapped, 0, 512u);
        mActorDummyFragCb->Unmap(0u, nullptr);
    }

    const uint64_t vbBytes = static_cast<uint64_t>(kMaxActorVertices) * sizeof(ActorGbufVertexCpu);
    for (uint32_t i = 0u; i < kFrameSlots; ++i) {
        if (!CreateUploadBuf(device, vbBytes, mActorVbUpload[i], &mActorVbMapped[i]) ||
            !CreateUploadBuf(device, sizeof(ActorFrameCBData), mActorCbUpload[i], &mActorCbMapped[i])) {
            return false;
        }
    }
    return true;
#else
    (void)device;
    return false;
#endif
}

bool SimpleGBufferFrontend::CreateSimpleCompPipeline(ID3D12Device* device) noexcept {
    if (device == nullptr) return false;
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = 4u; // t0=depth, t1=albedo/ldr, t2=normal, t3=mojangDepth
    srvRange.BaseShaderRegister                = 0u;
    srvRange.RegisterSpace                     = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.RegisterSpace  = 1u;
    params[0].Constants.Num32BitValues = 12u;
    params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

    params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1u;
    params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2u;
    rsDesc.pParameters   = params;
    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) {
        return false;
    }
    if (FAILED(device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                           IID_PPV_ARGS(mSimpleCompRootSig.ReleaseAndGetAddressOf())))) {
        return false;
    }
    // Pre-warm the standard 1x RGBA8 + D24S8 PSO to validate DXIL immediately at init
    return (GetOrCreateSimpleCompPso(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, 1u, false) != nullptr);
}

bool SimpleGBufferFrontend::CreateDownsamplePipeline(ID3D12Device* device) noexcept {
    if (device == nullptr) return false;
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = 5u; // t0..t4
    srvRange.BaseShaderRegister                = 0u;
    srvRange.RegisterSpace                     = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors                    = 5u; // u0..u4
    uavRange.BaseShaderRegister                = 0u;
    uavRange.RegisterSpace                     = 0u;
    uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].Descriptor.RegisterSpace  = 0u;
    params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1u;
    params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1u;
    params[2].DescriptorTable.pDescriptorRanges   = &uavRange;
    params[2].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 3u;
    rsDesc.pParameters   = params;
    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) return false;
    if (FAILED(device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                           IID_PPV_ARGS(mDownsampleRootSig.ReleaseAndGetAddressOf())))) return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = mDownsampleRootSig.Get();
    pso.CS             = D3D12_SHADER_BYTECODE{ kSimpleGbufDownsampleDXIL, sizeof(kSimpleGbufDownsampleDXIL) };
    if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(mDownsamplePso.ReleaseAndGetAddressOf())))) {
        mDownsampleRootSig.Reset();
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kFrameSlots * 10u;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(mDownsampleHeap.ReleaseAndGetAddressOf())))) {
        mDownsamplePso.Reset();
        mDownsampleRootSig.Reset();
        return false;
    }

    for (uint32_t i = 0u; i < kFrameSlots; ++i) {
        if (!CreateUploadBuf(device, 256ull, mDownsampleCbUpload[i], &mDownsampleCbMapped[i])) {
            return false;
        }
    }
    return true;
}

bool SimpleGBufferFrontend::DispatchDownsampleToScaled(
    ID3D12GraphicsCommandList*          cmdList,
    ID3D12Resource*                     dstC1,
    ID3D12Resource*                     dstC2,
    ID3D12Resource*                     dstC3,
    ID3D12Resource*                     dstC4,
    ID3D12Resource*                     dstDepth,
    uint32_t                            dstW,
    uint32_t                            dstH,
    const camera::CameraHistoryTracker& ptCam,
    uint32_t                            subOx,
    uint32_t                            subOy,
    bool                                useExactSubPx,
    uint32_t                            frameSlot
) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (cmdList == nullptr || !mDownsamplePso || !mDownsampleRootSig || !mDownsampleHeap ||
        !mColortex1 || !mColortex2 || !mColortex3 || !mColortex4 || !mDepthD32f ||
        dstC1 == nullptr || dstC2 == nullptr || dstC3 == nullptr || dstC4 == nullptr || dstDepth == nullptr ||
        mWidth == 0u || mHeight == 0u || dstW == 0u || dstH == 0u) {
        return false;
    }

    const uint32_t slot = frameSlot % kFrameSlots;
    abi::FrameConstants fc{};
    ptCam.FillFrameConstants(fc, camera::JitterSample{}, 0u, dstW, dstH, mWidth, mHeight, 0u);

    struct alignas(16) SimpleDownsampleCB {
        float    invViewProj[16];
        float    prevViewProj[16];
        uint32_t srcSize[2];
        uint32_t dstSize[2];
        uint32_t subOx;
        uint32_t subOy;
        uint32_t useExactSubPx;
        uint32_t pad0;
    } cb{};
    std::memcpy(cb.invViewProj,  fc.invViewProj,  sizeof(cb.invViewProj));
    std::memcpy(cb.prevViewProj, fc.prevViewProj, sizeof(cb.prevViewProj));
    cb.srcSize[0]    = mWidth;
    cb.srcSize[1]    = mHeight;
    cb.dstSize[0]    = dstW;
    cb.dstSize[1]    = dstH;
    cb.subOx         = subOx;
    cb.subOy         = subOy;
    cb.useExactSubPx = useExactSubPx ? 1u : 0u;
    std::memcpy(mDownsampleCbMapped[slot], &cb, sizeof(cb));

    const uint32_t base = slot * 10u;
    auto cpuAt = [&](uint32_t off) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = mDownsampleHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(base + off) * mCbvSrvInc;
        return h;
    };
    auto gpuAt = [&](uint32_t off) noexcept {
        D3D12_GPU_DESCRIPTOR_HANDLE h = mDownsampleHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(base + off) * mCbvSrvInc;
        return h;
    };

    auto mkSrv2D = [&](ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t off) noexcept {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                  = fmt;
        d.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels     = 1u;
        mDevice->CreateShaderResourceView(res, &d, cpuAt(off));
    };
    auto mkUav2D = [&](ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t off) noexcept {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format        = fmt;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        mDevice->CreateUnorderedAccessView(res, nullptr, &u, cpuAt(off));
    };

    mkSrv2D(mColortex1.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,     0u);
    mkSrv2D(mColortex2.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,     1u);
    mkSrv2D(mColortex3.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 2u);
    mkSrv2D(mColortex4.Get(), DXGI_FORMAT_R16G16_FLOAT,       3u);
    mkSrv2D(mDepthD32f.Get(), DXGI_FORMAT_R32_FLOAT,          4u);

    mkUav2D(dstC1,    DXGI_FORMAT_R8G8B8A8_UNORM,     5u);
    mkUav2D(dstC2,    DXGI_FORMAT_R8G8B8A8_UNORM,     6u);
    mkUav2D(dstC3,    DXGI_FORMAT_R16G16B16A16_FLOAT, 7u);
    mkUav2D(dstC4,    DXGI_FORMAT_R16G16_FLOAT,       8u);
    mkUav2D(dstDepth, DXGI_FORMAT_R32_FLOAT,          9u);

    ID3D12DescriptorHeap* heaps[1] = { mDownsampleHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(mDownsampleRootSig.Get());
    cmdList->SetPipelineState(mDownsamplePso.Get());
    cmdList->SetComputeRootConstantBufferView(0u, mDownsampleCbUpload[slot]->GetGPUVirtualAddress());
    cmdList->SetComputeRootDescriptorTable(1u, gpuAt(0u));
    cmdList->SetComputeRootDescriptorTable(2u, gpuAt(5u));
    cmdList->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
    return true;
}

ID3D12PipelineState* SimpleGBufferFrontend::GetOrCreateSimpleCompPso(
    DXGI_FORMAT rtvFmt,
    DXGI_FORMAT dsvFmt,
    uint32_t    sampleCount,
    bool        mojangIsReverseZ,
    bool        isPtLdr
) noexcept {
    if (mDevice == nullptr || mSimpleCompRootSig == nullptr) return nullptr;
    const uint32_t effSamples = std::max<uint32_t>(1u, sampleCount);
    const uint64_t key = (static_cast<uint64_t>(effSamples) << 41u) |
                         (isPtLdr ? (1ull << 40u) : 0ull) |
                         (mojangIsReverseZ ? (1ull << 39u) : 0ull) |
                         (static_cast<uint64_t>(dsvFmt) << 16u) |
                         static_cast<uint64_t>(rtvFmt);
    if (auto it = mSimpleCompPsos.find(key); it != mSimpleCompPsos.end()) {
        return it->second.Get();
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature                                   = mSimpleCompRootSig.Get();
    pso.VS                                               = D3D12_SHADER_BYTECODE{ kTerrainDepthBlitVSDXIL, sizeof(kTerrainDepthBlitVSDXIL) };
    if (isPtLdr) {
        pso.PS = (effSamples > 1u)
            ? D3D12_SHADER_BYTECODE{ kTerrainSimplePtCompMsaaPSDXIL, sizeof(kTerrainSimplePtCompMsaaPSDXIL) }
            : D3D12_SHADER_BYTECODE{ kTerrainSimplePtCompPSDXIL,     sizeof(kTerrainSimplePtCompPSDXIL) };
    } else {
        pso.PS = D3D12_SHADER_BYTECODE{ kTerrainSimpleCompPSDXIL, sizeof(kTerrainSimpleCompPSDXIL) };
    }
    pso.SampleMask                                       = UINT_MAX;
    pso.PrimitiveTopologyType                            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.SampleDesc.Count                                 = effSamples;
    pso.RasterizerState.FillMode                         = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode                         = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable                  = FALSE;
    if (isPtLdr) {
        // Phase 5C SRV-depth composite (identical to BedrockLOD's proven Simple/Fancy composite path):
        // DepthEnable=FALSE, no DSV bound, pixel shader samples promoted Mojang depth directly at t3!
        pso.DepthStencilState.DepthEnable                = FALSE;
        pso.DepthStencilState.DepthWriteMask             = D3D12_DEPTH_WRITE_MASK_ZERO;
        pso.DSVFormat                                    = DXGI_FORMAT_UNKNOWN;
    } else {
        pso.DepthStencilState.DepthEnable                = TRUE;
        pso.DepthStencilState.DepthWriteMask             = D3D12_DEPTH_WRITE_MASK_ALL;
        pso.DepthStencilState.DepthFunc                  = mojangIsReverseZ
            ? D3D12_COMPARISON_FUNC_GREATER_EQUAL
            : D3D12_COMPARISON_FUNC_LESS_EQUAL;
        pso.DSVFormat                                    = dsvFmt;
    }
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.NumRenderTargets                                 = 1u;
    pso.RTVFormats[0]                                    = rtvFmt;

    Microsoft::WRL::ComPtr<ID3D12PipelineState> built;
    if (FAILED(mDevice->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&built))) || !built) {
        return nullptr;
    }
    ID3D12PipelineState* raw = built.Get();
    mSimpleCompPsos.emplace(key, std::move(built));
    return raw;
}

bool SimpleGBufferFrontend::EnsureRenderTargets(uint32_t width, uint32_t height, bool allocTranslucent) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    return EnsureRenderTargetsLocked(width, height, allocTranslucent);
}

bool SimpleGBufferFrontend::EnsureRenderTargetsLocked(uint32_t width, uint32_t height, bool allocTranslucent) noexcept {
    if (mDevice == nullptr || width == 0u || height == 0u) return false;
    const bool transReady = !allocTranslucent || (mTransC6 != nullptr && mTransC7 != nullptr && mTransDepthD32f != nullptr);
    if (mWidth == width && mHeight == height && mColortex1 != nullptr && mDepthD32f != nullptr && transReady) {
        // Reclaim translucent + weather RTs cleanly via deferred release when switching down to LowVram4GB
        if (!allocTranslucent) {
            auto deferFree = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& r) noexcept {
                if (r != nullptr) {
                    mDeferredRtReleases.emplace_back(std::move(r), 6u);
                }
            };
            deferFree(mTransC6);
            deferFree(mTransC7);
            deferFree(mTransDepthD32f);
            deferFree(mWeatherDepthD24S8);
        }
        return true;
    }

    // Never destroy in-flight GPU render targets synchronously (prevents D3D12 UAF crash when
    // toggling Phase 5C 1280x720 <-> 3840x2160 or resizing the window!).
    DeferReleaseRenderTargetsLocked();

    D3D12_CLEAR_VALUE cZero{};
    cZero.Color[0] = 0.0f; cZero.Color[1] = 0.0f; cZero.Color[2] = 0.0f; cZero.Color[3] = 0.0f;

    D3D12_CLEAR_VALUE cSky1{};
    cSky1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cSky1.Color[0] = 1.0f; cSky1.Color[1] = 1.0f; cSky1.Color[2] = 1.0f; cSky1.Color[3] = 0.0f;
    D3D12_CLEAR_VALUE cSky2{};
    cSky2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cSky2.Color[0] = 0.04f; cSky2.Color[1] = 0.04f; cSky2.Color[2] = 0.04f; cSky2.Color[3] = 1.0f;
    D3D12_CLEAR_VALUE cSky3{};
    cSky3.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    cSky3.Color[0] = 0.0f; cSky3.Color[1] = -1.0f; cSky3.Color[2] = 0.0f; cSky3.Color[3] = 0.0f;

    const D3D12_RESOURCE_FLAGS rtUav = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cSky1, mColortex1)) return false;
    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cSky2, mColortex2)) return false;

    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cSky3, mColortex3)) return false;
    cZero.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cZero, mNativeHdrRgba16f)) return false;

    cZero.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R16G16_FLOAT, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cZero, mColortex4)) return false;

    cZero.Format = DXGI_FORMAT_R16G16B16A16_UINT;
    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R16G16B16A16_UINT, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cZero, mSemanticMat)) return false;

    D3D12_CLEAR_VALUE dZero{};
    dZero.Format               = DXGI_FORMAT_D32_FLOAT;
    dZero.DepthStencil.Depth   = 0.0f; // Reverse-Z sky clear
    dZero.DepthStencil.Stencil = 0u;
    if (!CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R32_TYPELESS,
                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dZero, mDepthD32f)) {
        return false;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtvBase = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    ID3D12Resource* rts[6] = {
        mColortex1.Get(), mColortex2.Get(), mColortex3.Get(),
        mColortex4.Get(), mSemanticMat.Get(), mNativeHdrRgba16f.Get()
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvBase;
        h.ptr += static_cast<SIZE_T>(i) * mRtvInc;
        mDevice->CreateRenderTargetView(rts[i], nullptr, h);
    }

    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format        = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    mDevice->CreateDepthStencilView(mDepthD32f.Get(), &dsv, mDsvHeap->GetCPUDescriptorHandleForHeapStart());

    if (allocTranslucent) {
        D3D12_CLEAR_VALUE cTr6{};
        cTr6.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D12_CLEAR_VALUE cTr7{};
        cTr7.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cTr6, mTransC6) &&
            CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, rtUav, D3D12_RESOURCE_STATE_RENDER_TARGET, &cTr7, mTransC7) &&
            CreateTex2D(mDevice.Get(), width, height, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dZero, mTransDepthD32f)) {
            D3D12_CPU_DESCRIPTOR_HANDLE h6 = rtvBase; h6.ptr += static_cast<SIZE_T>(7u) * mRtvInc;
            D3D12_CPU_DESCRIPTOR_HANDLE h7 = rtvBase; h7.ptr += static_cast<SIZE_T>(8u) * mRtvInc;
            mDevice->CreateRenderTargetView(mTransC6.Get(), nullptr, h6);
            mDevice->CreateRenderTargetView(mTransC7.Get(), nullptr, h7);
            D3D12_CPU_DESCRIPTOR_HANDLE hd = mDsvHeap->GetCPUDescriptorHandleForHeapStart(); hd.ptr += static_cast<SIZE_T>(2u) * mDsvInc;
            mDevice->CreateDepthStencilView(mTransDepthD32f.Get(), &dsv, hd);
        } else {
            mTransC6.Reset(); mTransC7.Reset(); mTransDepthD32f.Reset();
        }
    }

    mGpuTerrain.EnsureHiZResources(width, height);

    mWidth  = width;
    mHeight = height;

    // Populate IGBufferFrontend VibrantPtFrameResources contract (native RGBA16F + Reverse-Z D32F + 4 semantic G-buffers)
    std::memset(&mFrameRes, 0, sizeof(mFrameRes));
    mFrameRes.colortex0    = mNativeHdrRgba16f.Get();
    mFrameRes.colortex1    = mColortex1.Get();
    mFrameRes.colortex2    = mColortex2.Get();
    mFrameRes.colortex3    = mColortex3.Get();
    mFrameRes.colortex4    = mColortex4.Get();
    mFrameRes.colortex5    = mNativeHdrRgba16f.Get();
    mFrameRes.depthtex0    = mDepthD32f.Get();
    mFrameRes.renderWidth  = width;
    mFrameRes.renderHeight = height;
    mFrameRes.outputWidth  = width;
    mFrameRes.outputHeight = height;
    return true;
}

void SimpleGBufferFrontend::DeferReleaseRenderTargetsLocked() noexcept {
    auto push = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& r) noexcept {
        if (r != nullptr) {
            mDeferredRtReleases.emplace_back(std::move(r), 6u);
        }
    };
    push(mColortex1);
    push(mColortex2);
    push(mColortex3);
    push(mColortex4);
    push(mSemanticMat);
    push(mDepthD32f);
    push(mNativeHdrRgba16f);
    push(mTransC6);
    push(mTransC7);
    push(mTransDepthD32f);
    push(mWeatherDepthD24S8);
    mWidth  = 0u;
    mHeight = 0u;
}

void SimpleGBufferFrontend::TickDeferredReleasesLocked() noexcept {
    for (auto it = mDeferredRtReleases.begin(); it != mDeferredRtReleases.end(); ) {
        if (it->second <= 1u) {
            it = mDeferredRtReleases.erase(it);
        } else {
            --(it->second);
            ++it;
        }
    }
}

void SimpleGBufferFrontend::DestroyRenderTargets() noexcept {
    mColortex1.Reset();
    mColortex2.Reset();
    mColortex3.Reset();
    mColortex4.Reset();
    mSemanticMat.Reset();
    mDepthD32f.Reset();
    mNativeHdrRgba16f.Reset();
    mTransC6.Reset();
    mTransC7.Reset();
    mTransDepthD32f.Reset();
    mWeatherDepthD24S8.Reset();
    mDeferredRtReleases.clear();
    mWidth  = 0u;
    mHeight = 0u;
}

void SimpleGBufferFrontend::SyncHostTerrainSkipFlag(bool skipNativeTerrain) noexcept {
    RenderDragonFrontend::Instance().SetSkipSimpleTerrainChunks(skipNativeTerrain);
    const BedrockHostApiV3* v3 = QueryHostApiV3();
    if (v3 == nullptr || v3->SetPassSkipFlags == nullptr || v3->GetPassSkipFlags == nullptr) {
        return;
    }
    const uint32_t cur = v3->GetPassSkipFlags();
    const uint32_t next = skipNativeTerrain
        ? (cur | HOST_SKIP_NATIVE_TERRAIN)
        : (cur & ~HOST_SKIP_NATIVE_TERRAIN);
    if (next != cur) {
        v3->SetPassSkipFlags(next);
    }
}

void SimpleGBufferFrontend::SetEnabled(bool enabled, bool allowSkipNativeTerrain) noexcept {
    mEnabled.store(enabled, std::memory_order_release);
    const bool atlasLatched = terrain::TerrainAtlasCapture::Instance().HasConfirmedAlbedo();
    const bool readyToSkip  = enabled && allowSkipNativeTerrain &&
                              atlasLatched &&
                              mGpuTerrain.ArePipelinesReady() &&
                              (mSimpleCompRootSig != nullptr) &&
                              (mGpuTerrain.Stats().activeSubchunks >= 8u);
    SyncHostTerrainSkipFlag(readyToSkip);
}

namespace {
std::mutex                                              g_HarvestedKeysMutex;
std::unordered_set<dxr::SubchunkKey, dxr::SubchunkKeyHash> g_HarvestedKeys;
} // namespace

bool SimpleGBufferFrontend::QueueSubchunkFromMesh(
    const dxr::SubchunkKey&      key,
    const dxr::SubchunkMeshData& mesh,
    uint64_t                     currentFenceValue
) noexcept {
    if (!mInitialized.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mEnabled.load(std::memory_order_acquire) &&
        !core::SettingsStore::Instance().Snapshot().enableSimpleFrontend) {
        return false;
    }
    {
        std::lock_guard<std::mutex> hlk(g_HarvestedKeysMutex);
        if (g_HarvestedKeys.find(key) != g_HarvestedKeys.end()) {
            return true; // Track 1 Mojang-harvested mesh is authoritative for this subchunk
        }
    }
    return mGpuTerrain.QueueSubchunkFromMesh(key, mesh, currentFenceValue);
}

bool SimpleGBufferFrontend::QueueHarvestedSubchunkQuads(
    const dxr::SubchunkKey&           key,
    std::vector<terrain::TerrainQuad> quads,
    float                             boundsMinY,
    float                             boundsMaxY,
    uint32_t                          subchunkFlags,
    uint64_t                          currentFenceValue
) noexcept {
    if (!mInitialized.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mEnabled.load(std::memory_order_acquire) &&
        !core::SettingsStore::Instance().Snapshot().enableSimpleFrontend) {
        return false;
    }
    {
        std::lock_guard<std::mutex> hlk(g_HarvestedKeysMutex);
        g_HarvestedKeys.insert(key);
    }
    if (quads.empty()) {
        mGpuTerrain.RemoveSubchunk(key, currentFenceValue);
        return true;
    }
    return mGpuTerrain.QueueSubchunkUpload(key, std::move(quads), boundsMinY, boundsMaxY, subchunkFlags, currentFenceValue);
}

void SimpleGBufferFrontend::RemoveSubchunk(const dxr::SubchunkKey& key, uint64_t retireFenceValue) noexcept {
    {
        std::lock_guard<std::mutex> hlk(g_HarvestedKeysMutex);
        g_HarvestedKeys.erase(key);
    }
    if (!mInitialized.load(std::memory_order_acquire)) return;
    mGpuTerrain.RemoveSubchunk(key, retireFenceValue);
}

void SimpleGBufferFrontend::OnWorldReset(uint64_t retireFenceValue) noexcept {
    {
        std::lock_guard<std::mutex> hlk(g_HarvestedKeysMutex);
        g_HarvestedKeys.clear();
    }
    ClearCapturedWeather();
    if (mInitialized.load(std::memory_order_acquire)) {
        mGpuTerrain.ClearAllSubchunks(retireFenceValue);
    }
    terrain::TerrainAtlasCapture::Instance().OnWorldReset();
}

void SimpleGBufferFrontend::OnBeforeResize() noexcept {
    ClearCapturedWeather();
    terrain::TerrainAtlasCapture::Instance().OnBeforeResize();
}

void SimpleGBufferFrontend::SetFrameActorVertices(const std::vector<ActorGbufVertexCpu>& verts) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mPendingActorVerts = verts;
}

void SimpleGBufferFrontend::OnWeatherCmdListReset(ID3D12GraphicsCommandList* cmdList) noexcept {
    if (cmdList == nullptr) return;
    std::lock_guard<std::mutex> lk(mWeatherMutex);
    mWeatherDrawsByList.erase(cmdList);
}

void SimpleGBufferFrontend::CaptureWeatherDraw(ID3D12GraphicsCommandList* cmdList, const CapturedWeatherDraw& draw) noexcept {
    if (cmdList == nullptr || draw.companionPso == nullptr || draw.rootSig == nullptr) return;
    std::lock_guard<std::mutex> lk(mWeatherMutex);
    auto& vec = mWeatherDrawsByList[cmdList];
    if (vec.size() < 16u) {
        vec.push_back(draw);
    }
}

void SimpleGBufferFrontend::ClearCapturedWeather() noexcept {
    std::lock_guard<std::mutex> lk(mWeatherMutex);
    mWeatherDrawsByList.clear();
}

bool SimpleGBufferFrontend::ExecuteFrame(
    ID3D12GraphicsCommandList*          cmdList,
    const camera::CameraHistoryTracker& camera,
    const camera::JitterSample&         jitter,
    uint32_t                            frameIndex,
    uint32_t                            frameSlot,
    uint64_t                            completedFenceValue,
    uint64_t                            submitFenceValue,
    ID3D12Resource*                     mojangD24S8,
    D3D12_RESOURCE_STATES               mojangDepthState,
    uint32_t                            mojangDepthW,
    uint32_t                            mojangDepthH,
    bool                                mojangIsReverseZ,
    ID3D12Resource*                     mojangColorTarget,
    DXGI_FORMAT                         mojangColorFmt,
    D3D12_RESOURCE_STATES               mojangColorState,
    const float*                        sunDir3,
    const float*                        skyAmbient3,
    bool                                splitTranslucent
) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (cmdList == nullptr || !mInitialized.load(std::memory_order_acquire) || !mEnabled.load(std::memory_order_acquire)) {
        return false;
    }
    if (mWidth == 0u || mHeight == 0u || mColortex1 == nullptr || mDepthD32f == nullptr) {
        return false;
    }

    mFrameIndex.store(frameIndex, std::memory_order_relaxed);
    TickDeferredReleasesLocked();
    mGpuTerrain.ReclaimRetired(completedFenceValue);
    mGpuTerrain.FlushUploads(cmdList, frameSlot, submitFenceValue, camera.CameraPos());

    // Neutral valid sky guide buffer clears for DLSS-RR (matching gbuffer_rd_unpack.hlsl sky guides!)
    const float clearSky1[4] = { 1.0f, 1.0f, 1.0f, 0.0f };
    const float clearSky2[4] = { 0.04f, 0.04f, 0.04f, 1.0f };
    const float clearSky3[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
    const float clearZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const float* rtClears[5] = { clearSky1, clearSky2, clearSky3, clearZero, clearZero };
    D3D12_CPU_DESCRIPTOR_HANDLE rtvBase = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    terrain::TerrainRenderTargets rt{};
    rt.width         = mWidth;
    rt.height        = mHeight;
    rt.depthResource = mDepthD32f.Get();
    rt.dsvHandle     = mDsvHeap->GetCPUDescriptorHandleForHeapStart();

    for (uint32_t i = 0u; i < 5u; ++i) {
        rt.rtvHandles[i] = rtvBase;
        rt.rtvHandles[i].ptr += static_cast<SIZE_T>(i) * mRtvInc;
        cmdList->ClearRenderTargetView(rt.rtvHandles[i], rtClears[i], 0u, nullptr);
    }
    cmdList->ClearDepthStencilView(rt.dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0u, 0u, nullptr);

    const bool doSplitTrans = splitTranslucent && mGpuTerrain.HasTranslucentPipeline() &&
                              (mTransC6 != nullptr) && (mTransC7 != nullptr) && (mTransDepthD32f != nullptr);
    // 1. GPU-driven frustum + Hi-Z cull & single-draw ExecuteIndirect opaque terrain rasterization
    const bool terrainOk = mGpuTerrain.CullAndRender(
        cmdList, rt, camera, jitter,
        terrain::TerrainAtlasCapture::Instance(),
        frameIndex, frameSlot,
        doSplitTrans
    );

    // 2. Track 2 Phase B: Textured GPU-skinned Actor G-buffer rasterization into the same 5 MRTs + mDepthD32f
    //    Runs STRICTLY BEFORE copying mDepthD32f -> mTransDepthD32f and RenderTranslucent so entities
    //    appear cleanly behind glass panes & water and receive full DXR GI/shadows/reflections + DLSS-RR!
    const uint32_t slot = frameSlot % kFrameSlots;
    mBoundActorTextures[slot].clear(); // Previous use of this frame slot is retired; release old actor SRV refs
    auto& actorCap = dxr::ActorGeometryCapture::Instance();
    const auto& gpuBatches = actorCap.LastGbufBatches();
    ID3D12Resource* gpuActorVerts = actorCap.SkinnedGbufVertBuffer();
    if (!gpuBatches.empty() && gpuActorVerts != nullptr && mActorPso != nullptr &&
        mActorTexSrvHeap != nullptr && mActorCbMapped[slot] != nullptr) {
        const float* curVp   = camera.RelViewProj();
        const float* prevVp  = camera.HasPrevFrame() ? camera.PrevRelViewProj() : camera.RelViewProj();
        const float* curPos  = camera.CameraPos();
        const float* prevPos = camera.HasPrevFrame() ? camera.PrevCameraPos() : camera.CameraPos();

        ActorFrameCBData cb{};
        terrain::GpuDrivenTerrain::ConvertToReverseZViewProj(curVp, camera.IsDepthInverted(), cb.unjitteredViewProj);
        ApplyJitterToProjRowMajor(cb.unjitteredViewProj, jitter.xPx, jitter.yPx, mWidth, mHeight, cb.jitteredViewProj);
        terrain::GpuDrivenTerrain::ConvertToReverseZViewProj(prevVp, camera.IsDepthInverted(), cb.prevViewProj);
        cb.cameraPos[0]       = curPos[0];
        cb.cameraPos[1]       = curPos[1];
        cb.cameraPos[2]       = curPos[2];
        cb.cameraPos[3]       = camera.NearPlane();
        cb.prevCameraPos[0]   = prevPos[0];
        cb.prevCameraPos[1]   = prevPos[1];
        cb.prevCameraPos[2]   = prevPos[2];
        cb.prevCameraPos[3]   = camera.FarPlane();
        cb.renderSize[0]      = mWidth;
        cb.renderSize[1]      = mHeight;
        cb.frameIndex         = frameIndex;
        cb.normalMapStrength  = 0.75f;
        cb.cutoutAlphaRef     = 0.5f;
        std::memcpy(mActorCbMapped[slot], &cb, sizeof(cb));

        auto resolveActorSrvFmt = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
            switch (fmt) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
            case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
            case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
            case DXGI_FORMAT_BC1_TYPELESS:          return DXGI_FORMAT_BC1_UNORM;
            case DXGI_FORMAT_BC2_TYPELESS:          return DXGI_FORMAT_BC2_UNORM;
            case DXGI_FORMAT_BC3_TYPELESS:          return DXGI_FORMAT_BC3_UNORM;
            case DXGI_FORMAT_BC4_TYPELESS:          return DXGI_FORMAT_BC4_UNORM;
            case DXGI_FORMAT_BC5_TYPELESS:          return DXGI_FORMAT_BC5_UNORM;
            case DXGI_FORMAT_BC7_TYPELESS:          return DXGI_FORMAT_BC7_UNORM;
            default:                                return fmt;
            }
        };

        D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(mWidth), static_cast<float>(mHeight), 0.0f, 1.0f };
        D3D12_RECT sc{ 0, 0, static_cast<LONG>(mWidth), static_cast<LONG>(mHeight) };
        cmdList->RSSetViewports(1u, &vp);
        cmdList->RSSetScissorRects(1u, &sc);
        cmdList->OMSetRenderTargets(5u, rt.rtvHandles, FALSE, &rt.dsvHandle);
        cmdList->SetGraphicsRootSignature(mActorRootSig.Get());
        cmdList->SetPipelineState(mActorPso.Get());

        ID3D12DescriptorHeap* heaps[1] = { mActorTexSrvHeap.Get() };
        cmdList->SetDescriptorHeaps(1u, heaps);
        cmdList->SetGraphicsRootConstantBufferView(0u, mActorCbUpload[slot]->GetGPUVirtualAddress());
        cmdList->SetGraphicsRootShaderResourceView(1u, gpuActorVerts->GetGPUVirtualAddress());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const uint32_t heapBase = slot * kMaxActorTexBatches * 2u;
        const uint32_t batchCount = static_cast<uint32_t>(
            std::min<size_t>(gpuBatches.size(), kMaxActorTexBatches)
        );
        const D3D12_GPU_VIRTUAL_ADDRESS dummyCb1Va = mActorDummyFragCb ? mActorDummyFragCb->GetGPUVirtualAddress() : 0ull;
        mBoundActorTextures[slot].reserve(batchCount * 2u);
        for (uint32_t bi = 0u; bi < batchCount; ++bi) {
            const auto& b = gpuBatches[bi];
            if (b.vertexCount < 3u) continue;
            ID3D12Resource* tex0 = (b.albedoTex != nullptr) ? b.albedoTex.Get() : mActorDummyWhiteTex.Get();
            if (tex0 == nullptr) continue;
            const bool usingRealTex0 = (tex0 == b.albedoTex.Get());
            // Zero per-batch GetDesc(): SrvTexMeta already validated TEXTURE2D + SampleCount==1 + concrete format + mipLevels
            const DXGI_FORMAT srvFmt0 = usingRealTex0
                ? resolveActorSrvFmt(b.albedoFmt != DXGI_FORMAT_UNKNOWN ? b.albedoFmt : DXGI_FORMAT_R8G8B8A8_UNORM)
                : DXGI_FORMAT_R8G8B8A8_UNORM;
            if (srvFmt0 == DXGI_FORMAT_UNKNOWN) continue;
            if (usingRealTex0) {
                mBoundActorTextures[slot].push_back(b.albedoTex);
            }

            ID3D12Resource* tex1 = (b.secondaryTex != nullptr) ? b.secondaryTex.Get() : mActorDummyZeroTex.Get();
            const bool usingRealTex1 = (tex1 != nullptr && tex1 == b.secondaryTex.Get());
            const DXGI_FORMAT srvFmt1 = usingRealTex1
                ? resolveActorSrvFmt(b.secondaryFmt != DXGI_FORMAT_UNKNOWN ? b.secondaryFmt : DXGI_FORMAT_R8G8B8A8_UNORM)
                : DXGI_FORMAT_R8G8B8A8_UNORM;
            if (usingRealTex1) {
                mBoundActorTextures[slot].push_back(b.secondaryTex);
            }

            D3D12_CPU_DESCRIPTOR_HANDLE hCpu0 = mActorTexSrvHeap->GetCPUDescriptorHandleForHeapStart();
            hCpu0.ptr += static_cast<SIZE_T>(heapBase + bi * 2u) * mCbvSrvInc;
            D3D12_CPU_DESCRIPTOR_HANDLE hCpu1 = hCpu0;
            hCpu1.ptr += static_cast<SIZE_T>(mCbvSrvInc);
            D3D12_GPU_DESCRIPTOR_HANDLE hGpu = mActorTexSrvHeap->GetGPUDescriptorHandleForHeapStart();
            hGpu.ptr += static_cast<UINT64>(heapBase + bi * 2u) * mCbvSrvInc;

            D3D12_SHADER_RESOURCE_VIEW_DESC sd0{};
            sd0.Format                    = srvFmt0;
            sd0.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd0.Shader4ComponentMapping   = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd0.Texture2D.MostDetailedMip = 0u;
            sd0.Texture2D.MipLevels       = (usingRealTex0 && b.albedoMipLevels > 0u) ? b.albedoMipLevels : 1u;
            mDevice->CreateShaderResourceView(tex0, &sd0, hCpu0);

            D3D12_SHADER_RESOURCE_VIEW_DESC sd1{};
            sd1.Format                    = (srvFmt1 != DXGI_FORMAT_UNKNOWN) ? srvFmt1 : DXGI_FORMAT_R8G8B8A8_UNORM;
            sd1.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd1.Shader4ComponentMapping   = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd1.Texture2D.MostDetailedMip = 0u;
            sd1.Texture2D.MipLevels       = (usingRealTex1 && b.secondaryMipLevels > 0u) ? b.secondaryMipLevels : 1u;
            mDevice->CreateShaderResourceView(tex1 ? tex1 : tex0, &sd1, hCpu1);

            const bool hasCb1   = (b.cb1GpuVa != 0ull);
            const bool useTex1  = usingRealTex1 && b.psUsesSecondaryTex;
            // Exact per-PSO DXIL reflection packed into 4 root constants (0 extra DWORDs):
            //   [0]: bit0=hasTex0, bit1=hasTex1, bit2=hasDiscard, bit3=hasCb1,
            //        bits[4..6]=matKind(0=Actor/Base,1=Entity,2=ActorTint,3=ActorGlint),
            //        bit7=isEntityMat, bit8=useDiscardVal
            //   [1]: (albedoWidth & 0xFFFF) | ((albedoHeight & 0xFFFF) << 16)
            //   [2]: psRegsA (ov | colorBased<<8 | matCol<<16 | changeCol<<24)
            //   [3]: psRegsB (tint | glint<<8 | fpEpsOrDisc<<16 | tintedAlpha<<24)
            const uint32_t batchFlags = (usingRealTex0 ? 1u : 0u) |
                                        (useTex1 ? 2u : 0u) |
                                        (b.psHasDiscard ? 4u : 0u) |
                                        (hasCb1 ? 8u : 0u) |
                                        ((static_cast<uint32_t>(b.actorMatKind) & 7u) << 4u) |
                                        (b.isEntityMat ? 128u : 0u) |
                                        (b.psUseDiscardVal ? 256u : 0u);
            uint32_t batchConst[4] = {
                batchFlags,
                (b.albedoWidth & 0xFFFFu) | ((b.albedoHeight & 0xFFFFu) << 16u),
                b.psRegsA,
                b.psRegsB
            };
            cmdList->SetGraphicsRootDescriptorTable(2u, hGpu);
            cmdList->SetGraphicsRoot32BitConstants(3u, 4u, batchConst, 0u);
            cmdList->SetGraphicsRootConstantBufferView(4u, hasCb1 ? b.cb1GpuVa : dummyCb1Va);
            cmdList->DrawInstanced(b.vertexCount, 1u, b.firstVertex, 0u);
        }
    }

    // 3. Dedicated Translucent G-Buffer pass (water, glass, portals) + Pass 4 Weather
    if (doSplitTrans) {
        std::vector<CapturedWeatherDraw> weatherDraws;
        {
            std::lock_guard<std::mutex> wlk(mWeatherMutex);
            for (auto& kv : mWeatherDrawsByList) {
                for (const auto& wd : kv.second) {
                    weatherDraws.push_back(wd);
                }
            }
            mWeatherDrawsByList.clear();
        }
        const bool hasTransWork = (mGpuTerrain.ActiveTranslucentSubchunks() > 0u) || !weatherDraws.empty();
        D3D12_CPU_DESCRIPTOR_HANDLE transRtvs[2]{ rtvBase, rtvBase };
        transRtvs[0].ptr += static_cast<SIZE_T>(7u) * mRtvInc;
        transRtvs[1].ptr += static_cast<SIZE_T>(8u) * mRtvInc;
        cmdList->ClearRenderTargetView(transRtvs[0], clearZero, 0u, nullptr);
        cmdList->ClearRenderTargetView(transRtvs[1], clearZero, 0u, nullptr);

        if (hasTransWork) {
            // Seed translucent Reverse-Z depth from opaque depth (terrain + actors) so walls & mobs occlude behind them.
            D3D12_RESOURCE_BARRIER cpPre[2]{};
            cpPre[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            cpPre[0].Transition.pResource   = mDepthD32f.Get();
            cpPre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cpPre[0].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            cpPre[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cpPre[1]                        = cpPre[0];
            cpPre[1].Transition.pResource   = mTransDepthD32f.Get();
            cpPre[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            cmdList->ResourceBarrier(2u, cpPre);
            cmdList->CopyResource(mTransDepthD32f.Get(), mDepthD32f.Get());
            std::swap(cpPre[0].Transition.StateBefore, cpPre[0].Transition.StateAfter);
            std::swap(cpPre[1].Transition.StateBefore, cpPre[1].Transition.StateAfter);
            cmdList->ResourceBarrier(2u, cpPre);

            D3D12_CPU_DESCRIPTOR_HANDLE transDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
            transDsv.ptr += static_cast<SIZE_T>(2u) * mDsvInc;

            // Pass 4: Replay captured Simple-mode Weather.material.bin rain/snow curtains into mTransC6 ONLY
            // STRICTLY BEFORE RenderTranslucent so water/glass/portals cleanly overwrite mTransC6 with exact
            // clear-glass c6.a (zero milky windows in rain), while non-translucent sky/opaque pixels keep
            // c7.a == 0.0 -> CSTranslucent isRainOnly composites rain/snow at 0 DXR rays!
            if (!weatherDraws.empty()) {
                if (!mWeatherDepthD24S8) {
                    D3D12_CLEAR_VALUE dW{};
                    dW.Format               = DXGI_FORMAT_D24_UNORM_S8_UINT;
                    dW.DepthStencil.Depth   = mojangIsReverseZ ? 0.0f : 1.0f;
                    dW.DepthStencil.Stencil = 0u;
                    if (CreateTex2D(mDevice.Get(), mWidth, mHeight, DXGI_FORMAT_R24G8_TYPELESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dW, mWeatherDepthD24S8)) {
                        D3D12_DEPTH_STENCIL_VIEW_DESC wdsv{};
                        wdsv.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
                        wdsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                        D3D12_CPU_DESCRIPTOR_HANDLE hw = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
                        hw.ptr += static_cast<SIZE_T>(3u) * mDsvInc;
                        mDevice->CreateDepthStencilView(mWeatherDepthD24S8.Get(), &wdsv, hw);
                    }
                }
                if (mWeatherDepthD24S8) {
                    mGpuTerrain.BlitReverseZToD24S8(
                        cmdList,
                        mDepthD32f.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        mWidth, mHeight,
                        mWeatherDepthD24S8.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        mWidth, mHeight,
                        camera.NearPlane(), camera.FarPlane(),
                        camera.NearPlane(), camera.FarPlane(),
                        mojangIsReverseZ,
                        frameSlot
                    );
                    D3D12_CPU_DESCRIPTOR_HANDLE weatherDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
                    weatherDsv.ptr += static_cast<SIZE_T>(3u) * mDsvInc;

                    D3D12_VIEWPORT wvp{ 0.0f, 0.0f, static_cast<float>(mWidth), static_cast<float>(mHeight), 0.0f, 1.0f };
                    D3D12_RECT wsc{ 0, 0, static_cast<LONG>(mWidth), static_cast<LONG>(mHeight) };
                    cmdList->RSSetViewports(1u, &wvp);
                    cmdList->RSSetScissorRects(1u, &wsc);
                    cmdList->OMSetRenderTargets(1u, &transRtvs[0], FALSE, &weatherDsv);
                    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    for (const auto& wd : weatherDraws) {
                        if (wd.companionPso == nullptr || wd.rootSig == nullptr) continue;
                        if (wd.heapCount > 0u && wd.heaps[0] != nullptr) {
                            const UINT validHeaps = (wd.heapCount > 1u && wd.heaps[1] != nullptr) ? 2u : 1u;
                            cmdList->SetDescriptorHeaps(validHeaps, wd.heaps);
                        }
                        cmdList->SetGraphicsRootSignature(wd.rootSig);
                        cmdList->SetPipelineState(wd.companionPso);
                        for (UINT rp = 0u; rp < 16u; ++rp) {
                            if (wd.rootCbvs[rp] != 0ull) {
                                cmdList->SetGraphicsRootConstantBufferView(rp, wd.rootCbvs[rp]);
                            } else if (wd.rootTables[rp].ptr != 0ull) {
                                cmdList->SetGraphicsRootDescriptorTable(rp, wd.rootTables[rp]);
                            }
                        }
                        for (UINT vs = 0u; vs < 8u; ++vs) {
                            if ((wd.vbValidMask & (1u << vs)) != 0u) {
                                cmdList->IASetVertexBuffers(vs, 1u, &wd.vbViews[vs]);
                            }
                        }
                        if (wd.isIndexed) {
                            cmdList->IASetIndexBuffer(&wd.ibView);
                            cmdList->DrawIndexedInstanced(wd.countPerInst, wd.instCount, wd.startIdxOrV, wd.baseVertex, wd.startInst);
                        } else {
                            cmdList->DrawInstanced(wd.countPerInst, wd.instCount, wd.startIdxOrV, wd.startInst);
                        }
                    }
                }
            }

            if (mGpuTerrain.ActiveTranslucentSubchunks() > 0u) {
                mGpuTerrain.RenderTranslucent(cmdList, transRtvs, transDsv, mWidth, mHeight, frameSlot);
            }
        }
    } else {
        ClearCapturedWeather(); // Prevent stale weather draws when splitTranslucent is disabled
    }

    // 3. Build conservative min-depth Reverse-Z Hi-Z mip pyramid for next frame's occlusion culling
    mGpuTerrain.BuildHiZ(
        cmdList, mDepthD32f.Get(),
        D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_WRITE,
        mWidth, mHeight, frameSlot
    );

    // 4. Combined hardware depth-tested Color+Depth composite onto Mojang's Simple-mode SceneColor + SceneDepth
    //    Supports 1x, 2x, 4x, 8x MSAA; closer Mojang entities/clouds/water automatically win depth test,
    //    while terrain writes accurate depth into Mojang's D24S8/D32F for BedrockLOD immediately after!
    bool combinedCompDone = false;
    if (terrainOk && mojangColorTarget != nullptr && mojangD24S8 != nullptr && mSimpleCompRootSig != nullptr) {
        const D3D12_RESOURCE_DESC cd = mojangColorTarget->GetDesc();
        const D3D12_RESOURCE_DESC dd = mojangD24S8->GetDesc();
        auto resolveColorFmt = [](DXGI_FORMAT raw, DXGI_FORMAT view) noexcept -> DXGI_FORMAT {
            const DXGI_FORMAT f = (view != DXGI_FORMAT_UNKNOWN) ? view : raw;
            switch (f) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            default:                                return f;
            }
        };
        auto resolveDsvFmt = [](DXGI_FORMAT raw) noexcept -> DXGI_FORMAT {
            switch (raw) {
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_D24_UNORM_S8_UINT:     return DXGI_FORMAT_D24_UNORM_S8_UINT;
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT:             return DXGI_FORMAT_D32_FLOAT;
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:  return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            default:                                return DXGI_FORMAT_UNKNOWN;
            }
        };
        const DXGI_FORMAT concreteColorFmt = resolveColorFmt(cd.Format, mojangColorFmt);
        const DXGI_FORMAT concreteDsvFmt   = resolveDsvFmt(dd.Format);
        const uint32_t sampleCount = std::max<uint32_t>(1u, cd.SampleDesc.Count);
        ID3D12PipelineState* compPso = (concreteDsvFmt != DXGI_FORMAT_UNKNOWN && sampleCount == std::max<uint32_t>(1u, dd.SampleDesc.Count))
            ? GetOrCreateSimpleCompPso(concreteColorFmt, concreteDsvFmt, sampleCount, mojangIsReverseZ)
            : nullptr;

        if (compPso != nullptr && cd.Width > 0u && cd.Height > 0u) {
            const uint32_t srvBase = kFrameSlots + slot * 4u;
            D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = mActorSrvHeap->GetCPUDescriptorHandleForHeapStart();
            srvCpu.ptr += static_cast<SIZE_T>(srvBase) * mCbvSrvInc;
            D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = mActorSrvHeap->GetGPUDescriptorHandleForHeapStart();
            srvGpu.ptr += static_cast<UINT64>(srvBase) * mCbvSrvInc;

            auto mkSrv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t off) noexcept {
                D3D12_CPU_DESCRIPTOR_HANDLE h = srvCpu;
                h.ptr += static_cast<SIZE_T>(off) * mCbvSrvInc;
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format                  = fmt;
                sd.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels     = 1u;
                mDevice->CreateShaderResourceView(res, &sd, h);
            };
            mkSrv(mDepthD32f.Get(), DXGI_FORMAT_R32_FLOAT, 0u);
            mkSrv(mColortex1.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 1u);
            mkSrv(mColortex3.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 2u);
            mkSrv(mDepthD32f.Get(), DXGI_FORMAT_R32_FLOAT, 3u);

            D3D12_CPU_DESCRIPTOR_HANDLE outRtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
            outRtv.ptr += static_cast<SIZE_T>(6u) * mRtvInc;
            D3D12_RENDER_TARGET_VIEW_DESC rtvD{};
            rtvD.Format        = concreteColorFmt;
            rtvD.ViewDimension = (sampleCount > 1u) ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
            mDevice->CreateRenderTargetView(mojangColorTarget, &rtvD, outRtv);

            D3D12_CPU_DESCRIPTOR_HANDLE outDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
            outDsv.ptr += static_cast<SIZE_T>(1u) * mDsvInc;
            D3D12_DEPTH_STENCIL_VIEW_DESC dsvD{};
            dsvD.Format        = concreteDsvFmt;
            dsvD.ViewDimension = (sampleCount > 1u) ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
            mDevice->CreateDepthStencilView(mojangD24S8, &dsvD, outDsv);

            D3D12_RESOURCE_BARRIER pre[5]{};
            uint32_t pn = 0u;
            auto pushB = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
                if (before == after) return;
                pre[pn].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                pre[pn].Transition.pResource   = r;
                pre[pn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                pre[pn].Transition.StateBefore = before;
                pre[pn].Transition.StateAfter  = after;
                ++pn;
            };
            pushB(mDepthD32f.Get(),  D3D12_RESOURCE_STATE_DEPTH_WRITE,   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            pushB(mColortex1.Get(),  D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            pushB(mColortex3.Get(),  D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            pushB(mojangColorTarget, mojangColorState,                   D3D12_RESOURCE_STATE_RENDER_TARGET);
            pushB(mojangD24S8,       mojangDepthState,                   D3D12_RESOURCE_STATE_DEPTH_WRITE);
            if (pn > 0u) cmdList->ResourceBarrier(pn, pre);

            struct SimpleCompConsts {
                float    sunDirAndBright[4];
                float    skyAmbAndNear[4];
                uint32_t sizeAndFlags[4];
            } sc{};
            sc.sunDirAndBright[0] = (sunDir3 != nullptr) ? sunDir3[0] : 0.35f;
            sc.sunDirAndBright[1] = (sunDir3 != nullptr) ? sunDir3[1] : 0.85f;
            sc.sunDirAndBright[2] = (sunDir3 != nullptr) ? sunDir3[2] : 0.38f;
            sc.sunDirAndBright[3] = 1.0f;
            sc.skyAmbAndNear[0]   = (skyAmbient3 != nullptr) ? skyAmbient3[0] : 0.45f;
            sc.skyAmbAndNear[1]   = (skyAmbient3 != nullptr) ? skyAmbient3[1] : 0.52f;
            sc.skyAmbAndNear[2]   = (skyAmbient3 != nullptr) ? skyAmbient3[2] : 0.65f;
            sc.skyAmbAndNear[3]   = camera.NearPlane();
            sc.sizeAndFlags[0]    = mWidth;
            sc.sizeAndFlags[1]    = mHeight;
            sc.sizeAndFlags[2]    = mojangIsReverseZ ? 1u : 0u;
            const float farP      = camera.FarPlane();
            std::memcpy(&sc.sizeAndFlags[3], &farP, sizeof(uint32_t));

            D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(cd.Width), static_cast<float>(cd.Height), 0.0f, 1.0f };
            D3D12_RECT rect{ 0, 0, static_cast<LONG>(cd.Width), static_cast<LONG>(cd.Height) };
            ID3D12DescriptorHeap* heaps[1] = { mActorSrvHeap.Get() };
            cmdList->SetDescriptorHeaps(1u, heaps);
            cmdList->RSSetViewports(1u, &vp);
            cmdList->RSSetScissorRects(1u, &rect);
            cmdList->OMSetRenderTargets(1u, &outRtv, FALSE, &outDsv);
            cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmdList->SetGraphicsRootSignature(mSimpleCompRootSig.Get());
            cmdList->SetPipelineState(compPso);
            cmdList->SetGraphicsRoot32BitConstants(0u, 12u, &sc, 0u);
            cmdList->SetGraphicsRootDescriptorTable(1u, srvGpu);
            cmdList->DrawInstanced(3u, 1u, 0u, 0u);

            for (uint32_t bi = 0u; bi < pn; ++bi) {
                std::swap(pre[bi].Transition.StateBefore, pre[bi].Transition.StateAfter);
            }
            if (pn > 0u) cmdList->ResourceBarrier(pn, pre);
            combinedCompDone = true;
        }
    }

    // Fallback depth-only blit when caller passed mojangD24S8 without mojangColorTarget
    if (!combinedCompDone && mojangD24S8 != nullptr && mojangDepthW > 0u && mojangDepthH > 0u &&
        mojangD24S8->GetDesc().SampleDesc.Count == 1u) {
        mGpuTerrain.BlitReverseZToD24S8(
            cmdList,
            mDepthD32f.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            mWidth, mHeight,
            mojangD24S8, mojangDepthState, mojangDepthState,
            mojangDepthW, mojangDepthH,
            camera.NearPlane(), camera.FarPlane(),
            camera.NearPlane(), camera.FarPlane(),
            mojangIsReverseZ,
            frameSlot
        );
    }

    return terrainOk;
}

void SimpleGBufferFrontend::TransitionGbuffersForRayQuery(ID3D12GraphicsCommandList* cmdList, bool toSrv) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (cmdList == nullptr || !mColortex1 || !mColortex2 || !mColortex3 || !mColortex4 || !mDepthD32f) return;
    D3D12_RESOURCE_BARRIER b[8]{};
    uint32_t bn = 0u;
    auto pushB = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
        if (r == nullptr || before == after) return;
        b[bn].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[bn].Transition.pResource   = r;
        b[bn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[bn].Transition.StateBefore = before;
        b[bn].Transition.StateAfter  = after;
        ++bn;
    };
    const D3D12_RESOURCE_STATES rtA = toSrv ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES rtB = toSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    const D3D12_RESOURCE_STATES dpA = toSrv ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES dpB = toSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_DEPTH_WRITE;
    pushB(mColortex1.Get(), rtA, rtB);
    pushB(mColortex2.Get(), rtA, rtB);
    pushB(mColortex3.Get(), rtA, rtB);
    pushB(mColortex4.Get(), rtA, rtB);
    pushB(mDepthD32f.Get(), dpA, dpB);
    if (mTransC6 && mTransC7 && mTransDepthD32f) {
        pushB(mTransC6.Get(), rtA, rtB);
        pushB(mTransC7.Get(), rtA, rtB);
        pushB(mTransDepthD32f.Get(), dpA, dpB);
    }
    if (bn > 0u) cmdList->ResourceBarrier(bn, b);
}

bool SimpleGBufferFrontend::CompositeFinalLdrToSimple(
    ID3D12GraphicsCommandList*          cmdList,
    uint32_t                            frameSlot,
    ID3D12Resource*                     finalLdrTex,
    D3D12_RESOURCE_STATES               finalLdrState,
    ID3D12Resource*                     mojangColorTarget,
    DXGI_FORMAT                         mojangColorFmt,
    D3D12_RESOURCE_STATES               mojangColorState,
    ID3D12Resource*                     mojangDepthTarget,
    D3D12_RESOURCE_STATES               mojangDepthState,
    const camera::CameraHistoryTracker& ptCam,
    bool                                mojangIsReverseZ,
    bool                                entitiesAlreadyComposited
) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (cmdList == nullptr || finalLdrTex == nullptr || mojangColorTarget == nullptr ||
        mojangDepthTarget == nullptr || !mDepthD32f || !mSimpleCompRootSig || mWidth == 0u || mHeight == 0u) {
        return false;
    }

    const D3D12_RESOURCE_DESC cd = mojangColorTarget->GetDesc();
    const D3D12_RESOURCE_DESC dd = mojangDepthTarget->GetDesc();
    auto resolveColorFmt = [](DXGI_FORMAT raw, DXGI_FORMAT view) noexcept -> DXGI_FORMAT {
        const DXGI_FORMAT f = (view != DXGI_FORMAT_UNKNOWN) ? view : raw;
        switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:                                return f;
        }
    };
    auto resolveDepthSrvFmt = [](DXGI_FORMAT raw) noexcept -> DXGI_FORMAT {
        switch (raw) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:    return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:                return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        default:                                   return DXGI_FORMAT_UNKNOWN;
        }
    };
    const DXGI_FORMAT concreteColorFmt = resolveColorFmt(cd.Format, mojangColorFmt);
    const DXGI_FORMAT depthSrvFmt      = resolveDepthSrvFmt(dd.Format);
    const uint32_t sampleCount  = std::max<uint32_t>(1u, cd.SampleDesc.Count);
    const uint32_t depthSamples = std::max<uint32_t>(1u, dd.SampleDesc.Count);
    const bool depthSrvOk = (depthSrvFmt != DXGI_FORMAT_UNKNOWN) &&
                            ((dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0u);
    if (!depthSrvOk) {
        return false;
    }
    ID3D12PipelineState* pso = GetOrCreateSimpleCompPso(concreteColorFmt, DXGI_FORMAT_UNKNOWN, sampleCount, mojangIsReverseZ, true);
    if (pso == nullptr) return false;

    const uint32_t slot    = frameSlot % kFrameSlots;
    const uint32_t srvBase = kFrameSlots + slot * 4u;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = mActorSrvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(srvBase) * mCbvSrvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = mActorSrvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvBase) * mCbvSrvInc;

    auto mkSrv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t off, bool isMsaa) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvCpu;
        h.ptr += static_cast<SIZE_T>(off) * mCbvSrvInc;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                  = fmt;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (isMsaa) {
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            sd.ViewDimension       = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1u;
        }
        mDevice->CreateShaderResourceView(res, &sd, h);
    };
    mkSrv(mDepthD32f.Get(),   DXGI_FORMAT_R32_FLOAT, 0u, false);
    mkSrv(finalLdrTex,        DXGI_FORMAT_R8G8B8A8_UNORM, 1u, false);
    mkSrv(mColortex3.Get(),   DXGI_FORMAT_R16G16B16A16_FLOAT, 2u, false);
    mkSrv(mojangDepthTarget,  depthSrvFmt, 3u, depthSamples > 1u);

    D3D12_CPU_DESCRIPTOR_HANDLE outRtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    outRtv.ptr += static_cast<SIZE_T>(6u) * mRtvInc;
    D3D12_RENDER_TARGET_VIEW_DESC rtvD{};
    rtvD.Format        = concreteColorFmt;
    rtvD.ViewDimension = (sampleCount > 1u) ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    mDevice->CreateRenderTargetView(mojangColorTarget, &rtvD, outRtv);

    D3D12_RESOURCE_BARRIER pre[4]{};
    uint32_t pn = 0u;
    auto pushB = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
        if (before == after) return;
        pre[pn].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        pre[pn].Transition.pResource   = r;
        pre[pn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        pre[pn].Transition.StateBefore = before;
        pre[pn].Transition.StateAfter  = after;
        ++pn;
    };
    pushB(mDepthD32f.Get(),  D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pushB(finalLdrTex,       finalLdrState,                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pushB(mojangColorTarget, mojangColorState,                 D3D12_RESOURCE_STATE_RENDER_TARGET);
    pushB(mojangDepthTarget, mojangDepthState,                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (pn > 0u) cmdList->ResourceBarrier(pn, pre);

    struct SimpleCompConsts {
        float    sunDirAndBright[4];
        float    skyAmbAndNear[4];
        uint32_t sizeAndFlags[4];
    } sc{};
    sc.skyAmbAndNear[3] = ptCam.NearPlane();
    sc.sizeAndFlags[0]  = mWidth;
    sc.sizeAndFlags[1]  = mHeight;
    sc.sizeAndFlags[2]  = (mojangIsReverseZ ? 1u : 0u) | (entitiesAlreadyComposited ? 2u : 0u);
    const float farP    = ptCam.FarPlane();
    std::memcpy(&sc.sizeAndFlags[3], &farP, sizeof(uint32_t));

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(cd.Width), static_cast<float>(cd.Height), 0.0f, 1.0f };
    D3D12_RECT rect{ 0, 0, static_cast<LONG>(cd.Width), static_cast<LONG>(cd.Height) };
    ID3D12DescriptorHeap* heaps[1] = { mActorSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &rect);
    cmdList->OMSetRenderTargets(1u, &outRtv, FALSE, nullptr);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->SetGraphicsRootSignature(mSimpleCompRootSig.Get());
    cmdList->SetPipelineState(pso);
    cmdList->SetGraphicsRoot32BitConstants(0u, 12u, &sc, 0u);
    cmdList->SetGraphicsRootDescriptorTable(1u, srvGpu);
    cmdList->DrawInstanced(3u, 1u, 0u, 0u);

    for (uint32_t bi = 0u; bi < pn; ++bi) {
        std::swap(pre[bi].Transition.StateBefore, pre[bi].Transition.StateAfter);
    }
    if (pn > 0u) cmdList->ResourceBarrier(pn, pre);
    return true;
}

} // namespace vibrantpt::hook
