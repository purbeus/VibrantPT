#include "dxr/PtDenoiserPass.h"

#include "dxr/PtDenoiseTemporalDXIL.h"
#include "dxr/PtDenoiseAtrousDXIL.h"

#include <algorithm>
#include <cstring>

namespace vibrantpt::dxr {

namespace {

struct PtDenoiseCB {
    uint32_t width;
    uint32_t height;
    uint32_t frameIndex;
    uint32_t flags;
    float    nearPlane;
    float    farPlane;
    int32_t  stepSize;
    float    phiColor;
    float    phiNormal;
    float    phiDepth;
    float    maxHistory;
    float    pad0;
};
static_assert(sizeof(PtDenoiseCB) == 48u, "PtDenoiseCB must be 12 32-bit constants");

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return DXGI_FORMAT_R32_FLOAT;
    }
}

bool CreateTex2D(
    ID3D12Device*                           device,
    uint32_t                                width,
    uint32_t                                height,
    DXGI_FORMAT                             fmt,
    D3D12_RESOURCE_STATES                   initState,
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
    rd.Format           = fmt;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr,
        IID_PPV_ARGS(outRes.ReleaseAndGetAddressOf())
    ));
}

void WriteTexSrv(
    ID3D12Device*               device,
    D3D12_CPU_DESCRIPTOR_HANDLE dst,
    ID3D12Resource*             res,
    DXGI_FORMAT                 overrideFmt = DXGI_FORMAT_UNKNOWN
) noexcept {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping   = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels       = 1u;
    sd.Format                    = (overrideFmt != DXGI_FORMAT_UNKNOWN)
        ? overrideFmt
        : (res ? res->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT);
    device->CreateShaderResourceView(res, &sd, dst);
}

void WriteTexUav(
    ID3D12Device*               device,
    D3D12_CPU_DESCRIPTOR_HANDLE dst,
    ID3D12Resource*             res,
    DXGI_FORMAT                 nullFallbackFmt = DXGI_FORMAT_R16G16B16A16_FLOAT
) noexcept {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Format        = res ? res->GetDesc().Format : nullFallbackFmt;
    device->CreateUnorderedAccessView(res, nullptr, &ud, dst);
}

D3D12_RESOURCE_BARRIER MakeBarrier(
    ID3D12Resource*       res,
    D3D12_RESOURCE_STATES beforeS,
    D3D12_RESOURCE_STATES afterS
) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = beforeS;
    b.Transition.StateAfter  = afterS;
    return b;
}

} // namespace

bool PtDenoiserPass::EnsurePipelines(ID3D12Device* device) noexcept {
    if (mRootSig && mTemporalPso && mAtrousPso && mDescHeap && mDevice == device) {
        return true;
    }
    if (device == nullptr) return false;
    mDevice  = device;
    mDescInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = kSrvsPerPass;
    srvRange.BaseShaderRegister                = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors                    = kUavsPerPass;
    uavRange.BaseShaderRegister                = 0u;
    uavRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.Num32BitValues = sizeof(PtDenoiseCB) / 4u;
    params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;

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
    rsDesc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(::D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) {
        return false;
    }
    if (FAILED(device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&mRootSig)))) {
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = mRootSig.Get();
    pd.CS             = { kPtDenoiseTemporalDXIL, sizeof(kPtDenoiseTemporalDXIL) };
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mTemporalPso)))) {
        return false;
    }
    pd.CS = { kPtDenoiseAtrousDXIL, sizeof(kPtDenoiseAtrousDXIL) };
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mAtrousPso)))) {
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kFrameSlots * kDescsPerSlot;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&mDescHeap)))) {
        return false;
    }
    return true;
}

bool PtDenoiserPass::EnsureTextures(ID3D12Device* device, uint32_t width, uint32_t height) noexcept {
    if (width == 0u || height == 0u) return false;
    if (mWidth == width && mHeight == height && mHistIrrad[0] && mAtrousA && mAtrousB) {
        return true;
    }

    auto defer = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& r) {
        if (r) mDeferred.push_back(DeferredTex{ std::move(r), 4u });
    };
    defer(mHistIrrad[0]); defer(mHistIrrad[1]);
    defer(mHistMom[0]);   defer(mHistMom[1]);
    defer(mHistGeo[0]);   defer(mHistGeo[1]);
    defer(mAtrousA);      defer(mAtrousB);

    const bool ok =
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistIrrad[0]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistIrrad[1]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16_FLOAT,       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistMom[0]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16_FLOAT,       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistMom[1]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistGeo[0]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mHistGeo[1]) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          mAtrousA) &&
        CreateTex2D(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          mAtrousB);

    if (!ok) {
        mWidth = 0u; mHeight = 0u;
        return false;
    }
    mWidth      = width;
    mHeight     = height;
    mPingPong   = 0u;
    mForceReset = true;
    return true;
}

void PtDenoiserPass::TickDeferredReleases() noexcept {
    for (auto it = mDeferred.begin(); it != mDeferred.end();) {
        if (it->framesLeft > 1u) {
            --it->framesLeft;
            ++it;
        } else {
            it = mDeferred.erase(it);
        }
    }
}

bool PtDenoiserPass::Dispatch(
    ID3D12GraphicsCommandList*          cmdList,
    ID3D12Device*                       device,
    const abi::VibrantPtFrameResources& frameRes,
    ID3D12Resource*                     roughnessRes,
    const camera::CameraHistoryTracker& cam,
    uint32_t                            frameIndex,
    bool                                resetHistory
) noexcept {
    if (cmdList == nullptr || device == nullptr || roughnessRes == nullptr ||
        frameRes.colortex0 == nullptr || frameRes.colortex1 == nullptr ||
        frameRes.colortex3 == nullptr || frameRes.colortex4 == nullptr ||
        frameRes.depthtex0 == nullptr || frameRes.renderWidth == 0u || frameRes.renderHeight == 0u) {
        return false;
    }
    TickDeferredReleases();
    if (!EnsurePipelines(device) || !EnsureTextures(device, frameRes.renderWidth, frameRes.renderHeight)) {
        return false;
    }

    const uint32_t w = frameRes.renderWidth;
    const uint32_t h = frameRes.renderHeight;
    const uint32_t gx = (w + 7u) / 8u;
    const uint32_t gy = (h + 7u) / 8u;
    const uint32_t curr = mPingPong & 1u;
    const uint32_t prev = 1u - curr;
    const bool doReset = resetHistory || mForceReset || !cam.HasPrevFrame();
    mForceReset = false;

    const DXGI_FORMAT depSrvFmt = ResolveDepthSrvFormat(frameRes.depthtex0->GetDesc().Format);
    const uint32_t slotBase = (mSlotCursor++ % kFrameSlots) * kDescsPerSlot;

    const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = mDescHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = mDescHeap->GetGPUDescriptorHandleForHeapStart();
    auto cpuAt = [&](uint32_t idx) noexcept -> D3D12_CPU_DESCRIPTOR_HANDLE {
        return { cpuStart.ptr + static_cast<SIZE_T>(slotBase + idx) * mDescInc };
    };
    auto gpuAt = [&](uint32_t idx) noexcept -> D3D12_GPU_DESCRIPTOR_HANDLE {
        return { gpuStart.ptr + static_cast<UINT64>(slotBase + idx) * mDescInc };
    };

    PtDenoiseCB cb{};
    cb.width      = w;
    cb.height     = h;
    cb.frameIndex = frameIndex;
    cb.flags      = (doReset ? 1u : 0u) | (cam.IsDepthInverted() ? 2u : 0u);
    cb.nearPlane  = std::max(cam.NearPlane(), 0.01f);
    cb.farPlane   = std::max(cam.FarPlane(), cb.nearPlane + 1.0f);
    cb.stepSize   = 1;
    cb.phiColor   = 2.6f;
    cb.phiNormal  = 64.0f;
    cb.phiDepth   = 0.045f;
    cb.maxHistory = 16.0f;

    ID3D12DescriptorHeap* heaps[1] = { mDescHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(mRootSig.Get());

    // ---------------- Pass 0: Temporal Reprojection ----------------
    {
        const uint32_t base = 0u;
        WriteTexSrv(device, cpuAt(base + 0u), frameRes.colortex0);
        WriteTexSrv(device, cpuAt(base + 1u), frameRes.colortex1);
        WriteTexSrv(device, cpuAt(base + 2u), frameRes.colortex3);
        WriteTexSrv(device, cpuAt(base + 3u), frameRes.colortex4);
        WriteTexSrv(device, cpuAt(base + 4u), frameRes.depthtex0, depSrvFmt);
        WriteTexSrv(device, cpuAt(base + 5u), roughnessRes);
        WriteTexSrv(device, cpuAt(base + 6u), mHistIrrad[prev].Get());
        WriteTexSrv(device, cpuAt(base + 7u), mHistMom[prev].Get());
        WriteTexSrv(device, cpuAt(base + 8u), mHistGeo[prev].Get());
        WriteTexUav(device, cpuAt(base + 9u),  mHistIrrad[curr].Get());
        WriteTexUav(device, cpuAt(base + 10u), mHistMom[curr].Get());
        WriteTexUav(device, cpuAt(base + 11u), mHistGeo[curr].Get());
        WriteTexUav(device, cpuAt(base + 12u), mAtrousA.Get());

        const D3D12_RESOURCE_BARRIER b0[3] = {
            MakeBarrier(mHistIrrad[curr].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            MakeBarrier(mHistMom[curr].Get(),   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            MakeBarrier(mHistGeo[curr].Get(),   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        cmdList->ResourceBarrier(3u, b0);

        cmdList->SetPipelineState(mTemporalPso.Get());
        cmdList->SetComputeRoot32BitConstants(0u, sizeof(PtDenoiseCB) / 4u, &cb, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, gpuAt(base));
        cmdList->SetComputeRootDescriptorTable(2u, gpuAt(base + kSrvsPerPass));
        cmdList->Dispatch(gx, gy, 1u);
    }

    auto writeAtrousPassDescs = [&](uint32_t passIdx, ID3D12Resource* srcTex, ID3D12Resource* dstTex) {
        const uint32_t base = passIdx * kDescsPerPass;
        WriteTexSrv(device, cpuAt(base + 0u), srcTex);
        WriteTexSrv(device, cpuAt(base + 1u), frameRes.colortex1);
        WriteTexSrv(device, cpuAt(base + 2u), frameRes.colortex3);
        WriteTexSrv(device, cpuAt(base + 3u), frameRes.colortex4);
        WriteTexSrv(device, cpuAt(base + 4u), frameRes.depthtex0, depSrvFmt);
        WriteTexSrv(device, cpuAt(base + 5u), roughnessRes);
        WriteTexSrv(device, cpuAt(base + 6u), mHistIrrad[curr].Get());
        WriteTexSrv(device, cpuAt(base + 7u), mHistMom[curr].Get());
        WriteTexSrv(device, cpuAt(base + 8u), mHistGeo[curr].Get());
        WriteTexUav(device, cpuAt(base + 9u),  dstTex);
        WriteTexUav(device, cpuAt(base + 10u), nullptr, DXGI_FORMAT_R16G16_FLOAT);
        WriteTexUav(device, cpuAt(base + 11u), nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
        WriteTexUav(device, cpuAt(base + 12u), nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
    };

    cmdList->SetPipelineState(mAtrousPso.Get());

    // ---------------- Pass 1: A-Trous step=1 (A -> B) ----------------
    {
        const D3D12_RESOURCE_BARRIER b1[4] = {
            MakeBarrier(mHistIrrad[curr].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mHistMom[curr].Get(),   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mHistGeo[curr].Get(),   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mAtrousA.Get(),         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        };
        cmdList->ResourceBarrier(4u, b1);

        writeAtrousPassDescs(1u, mAtrousA.Get(), mAtrousB.Get());
        cb.stepSize = 1;
        cb.flags    = (cam.IsDepthInverted() ? 2u : 0u);
        cmdList->SetComputeRoot32BitConstants(0u, sizeof(PtDenoiseCB) / 4u, &cb, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, gpuAt(1u * kDescsPerPass));
        cmdList->SetComputeRootDescriptorTable(2u, gpuAt(1u * kDescsPerPass + kSrvsPerPass));
        cmdList->Dispatch(gx, gy, 1u);
    }

    // ---------------- Pass 2: A-Trous step=2 (B -> A) ----------------
    {
        const D3D12_RESOURCE_BARRIER b2[2] = {
            MakeBarrier(mAtrousB.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mAtrousA.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        cmdList->ResourceBarrier(2u, b2);

        writeAtrousPassDescs(2u, mAtrousB.Get(), mAtrousA.Get());
        cb.stepSize = 2;
        cmdList->SetComputeRoot32BitConstants(0u, sizeof(PtDenoiseCB) / 4u, &cb, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, gpuAt(2u * kDescsPerPass));
        cmdList->SetComputeRootDescriptorTable(2u, gpuAt(2u * kDescsPerPass + kSrvsPerPass));
        cmdList->Dispatch(gx, gy, 1u);
    }

    // ---------------- Pass 3: A-Trous step=4 + Remodulate (A -> colortex0) ----------------
    {
        const D3D12_RESOURCE_BARRIER b3[3] = {
            MakeBarrier(mAtrousA.Get(),    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mAtrousB.Get(),    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            MakeBarrier(frameRes.colortex0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        cmdList->ResourceBarrier(3u, b3);

        writeAtrousPassDescs(3u, mAtrousA.Get(), frameRes.colortex0);
        cb.stepSize = 4;
        cb.flags    = (cam.IsDepthInverted() ? 2u : 0u) | 4u; // kFlagFinalAtrous
        cmdList->SetComputeRoot32BitConstants(0u, sizeof(PtDenoiseCB) / 4u, &cb, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, gpuAt(3u * kDescsPerPass));
        cmdList->SetComputeRootDescriptorTable(2u, gpuAt(3u * kDescsPerPass + kSrvsPerPass));
        cmdList->Dispatch(gx, gy, 1u);

        const D3D12_RESOURCE_BARRIER bPost[2] = {
            MakeBarrier(frameRes.colortex0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            MakeBarrier(mAtrousA.Get(),     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        cmdList->ResourceBarrier(2u, bPost);
    }

    mPingPong ^= 1u;
    return true;
}

void PtDenoiserPass::OnResize() noexcept {
    mForceReset = true;
}

void PtDenoiserPass::ReleaseResources() noexcept {
    mDeferred.clear();
    mHistIrrad[0].Reset(); mHistIrrad[1].Reset();
    mHistMom[0].Reset();   mHistMom[1].Reset();
    mHistGeo[0].Reset();   mHistGeo[1].Reset();
    mAtrousA.Reset();      mAtrousB.Reset();
    mDescHeap.Reset();
    mTemporalPso.Reset();
    mAtrousPso.Reset();
    mRootSig.Reset();
    mDevice     = nullptr;
    mWidth      = 0u;
    mHeight     = 0u;
    mPingPong   = 0u;
    mForceReset = true;
}

} // namespace vibrantpt::dxr
