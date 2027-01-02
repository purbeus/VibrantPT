#include "terrain/GpuDrivenTerrain.h"
#include "core/AsyncLogger.h"
#include "interop/BedrockHostApiV3.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "dxr/TerrainCullDXIL.h"
#include "dxr/TerrainHiZDXIL.h"
#include "dxr/TerrainRenderVSDXIL.h"
#include "dxr/TerrainRenderPSDXIL.h"
#include "dxr/TerrainRenderOpaqueVSDXIL.h"
#include "dxr/TerrainRenderTransVSDXIL.h"
#include "dxr/TerrainRenderTransPSDXIL.h"
#include "dxr/TerrainDepthBlitVSDXIL.h"
#include "dxr/TerrainDepthBlitPSDXIL.h"
#define VPT_HAS_TERRAIN_CULL_DXIL 1
#define VPT_HAS_TERRAIN_HIZ_DXIL 1
#define VPT_HAS_TERRAIN_RENDER_VS_DXIL 1
#define VPT_HAS_TERRAIN_RENDER_PS_DXIL 1
#define VPT_HAS_TERRAIN_DEPTH_BLIT_VS_DXIL 1
#define VPT_HAS_TERRAIN_DEPTH_BLIT_PS_DXIL 1

namespace vibrantpt::terrain {

namespace {

bool CreateBufferResource(
    ID3D12Device*                           device,
    uint64_t                                sizeBytes,
    D3D12_HEAP_TYPE                         heapType,
    D3D12_RESOURCE_FLAGS                    flags,
    D3D12_RESOURCE_STATES                   initState,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes
) noexcept {
    if (device == nullptr || sizeBytes == 0ull) return false;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heapType;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = sizeBytes;
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags            = flags;

    return SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr,
        IID_PPV_ARGS(outRes.ReleaseAndGetAddressOf())
    ));
}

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
    default:
        return DXGI_FORMAT_R32_FLOAT;
    }
}

void TransitionResource(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            res,
    D3D12_RESOURCE_STATES      beforeState,
    D3D12_RESOURCE_STATES      afterState,
    UINT                       subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
) noexcept {
    if (cmdList == nullptr || res == nullptr || beforeState == afterState) {
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.Subresource = subresource;
    b.Transition.StateBefore = beforeState;
    b.Transition.StateAfter  = afterState;
    cmdList->ResourceBarrier(1u, &b);
}

D3D12_SHADER_BYTECODE PickBytecode(
    const D3D12_SHADER_BYTECODE* overrideBc,
    const void*                  fallbackData,
    size_t                       fallbackBytes
) noexcept {
    if (overrideBc != nullptr && overrideBc->pShaderBytecode != nullptr && overrideBc->BytecodeLength > 0u) {
        return *overrideBc;
    }
    return D3D12_SHADER_BYTECODE{ fallbackData, fallbackBytes };
}

} // namespace

// ============================================================================
// QuadRangeAllocator
// ============================================================================
void GpuDrivenTerrain::QuadRangeAllocator::Reset(uint32_t totalQuads) noexcept {
    mCapacityQuads = totalQuads;
    mUsedQuads     = 0u;
    mFreeRanges.clear();
    if (totalQuads > 0u) {
        mFreeRanges.push_back(QuadRange{ 0u, totalQuads });
    }
}

GpuDrivenTerrain::QuadRange GpuDrivenTerrain::QuadRangeAllocator::Allocate(uint32_t quadCount) noexcept {
    if (quadCount == 0u || quadCount > mCapacityQuads) {
        return {};
    }
    for (size_t i = 0u; i < mFreeRanges.size(); ++i) {
        QuadRange& blk = mFreeRanges[i];
        if (blk.countQuads >= quadCount) {
            const uint32_t allocOffset = blk.offsetQuads;
            if (blk.countQuads == quadCount) {
                mFreeRanges.erase(mFreeRanges.begin() + static_cast<ptrdiff_t>(i));
            } else {
                blk.offsetQuads += quadCount;
                blk.countQuads  -= quadCount;
            }
            mUsedQuads += quadCount;
            return QuadRange{ allocOffset, quadCount };
        }
    }
    return {};
}

void GpuDrivenTerrain::QuadRangeAllocator::Free(QuadRange range) noexcept {
    if (!range.Valid()) {
        return;
    }
    mUsedQuads = (mUsedQuads >= range.countQuads) ? (mUsedQuads - range.countQuads) : 0u;

    auto it = mFreeRanges.begin();
    while (it != mFreeRanges.end() && it->offsetQuads < range.offsetQuads) {
        ++it;
    }
    it = mFreeRanges.insert(it, range);

    // Coalesce with next block
    if (it + 1 != mFreeRanges.end()) {
        auto nextIt = it + 1;
        if (it->offsetQuads + it->countQuads == nextIt->offsetQuads) {
            it->countQuads += nextIt->countQuads;
            mFreeRanges.erase(nextIt);
        }
    }
    // Coalesce with previous block
    if (it != mFreeRanges.begin()) {
        auto prevIt = it - 1;
        if (prevIt->offsetQuads + prevIt->countQuads == it->offsetQuads) {
            prevIt->countQuads += it->countQuads;
            mFreeRanges.erase(it);
        }
    }
}

// ============================================================================
// Matrix & Frustum Helpers
// ============================================================================
void GpuDrivenTerrain::ConvertToReverseZViewProj(
    const float srcRowMajor[16],
    bool        srcAlreadyReverseZ,
    float       dstRowMajor[16]
) noexcept {
    std::memcpy(dstRowMajor, srcRowMajor, sizeof(float) * 16u);
    if (!srcAlreadyReverseZ) {
        // Exact algebraic identity for D3D [0,1] perspective: z_rev = w - z_std
        dstRowMajor[2]  = srcRowMajor[3]  - srcRowMajor[2];
        dstRowMajor[6]  = srcRowMajor[7]  - srcRowMajor[6];
        dstRowMajor[10] = srcRowMajor[11] - srcRowMajor[10];
        dstRowMajor[14] = srcRowMajor[15] - srcRowMajor[14];
    }
}

void GpuDrivenTerrain::ExtractReverseZFrustumPlanes(
    const float m[16],
    float       outPlanes[6][4]
) noexcept {
    // Row-major clip = p * M => clip.c = p.x*m[0+c] + p.y*m[4+c] + p.z*m[8+c] + m[12+c]
    auto setNorm = [&](uint32_t idx, float a, float b, float c, float d) {
        const float len = std::sqrt(a * a + b * b + c * c);
        const float inv = (len > 1e-6f) ? (1.0f / len) : 1.0f;
        outPlanes[idx][0] = a * inv;
        outPlanes[idx][1] = b * inv;
        outPlanes[idx][2] = c * inv;
        outPlanes[idx][3] = d * inv;
    };

    // Left:   w + x >= 0
    setNorm(0u, m[3] + m[0], m[7] + m[4], m[11] + m[8], m[15] + m[12]);
    // Right:  w - x >= 0
    setNorm(1u, m[3] - m[0], m[7] - m[4], m[11] - m[8], m[15] - m[12]);
    // Bottom: w + y >= 0
    setNorm(2u, m[3] + m[1], m[7] + m[5], m[11] + m[9], m[15] + m[13]);
    // Top:    w - y >= 0
    setNorm(3u, m[3] - m[1], m[7] - m[5], m[11] - m[9], m[15] - m[13]);
    // Far (Reverse-Z: z >= 0)
    setNorm(4u, m[2], m[6], m[10], m[14]);
    // Near (Reverse-Z: w - z >= 0)
    setNorm(5u, m[3] - m[2], m[7] - m[6], m[11] - m[10], m[15] - m[14]);
}

// ============================================================================
// Lifecycle & Resource Setup
// ============================================================================
bool GpuDrivenTerrain::Initialize(
    ID3D12Device*                 device,
    const GpuDrivenTerrainConfig& config,
    const TerrainShaderBytecodes* bytecodes
) noexcept {
    if (device == nullptr || config.maxQuads == 0u || config.maxSubchunkSlots == 0u) {
        return false;
    }
    if (mInitialized && mDevice.Get() == device) {
        return true;
    }

    Shutdown();
    mDevice = device;
    mConfig = config;

    if (!CreateCoreBuffers() ||
        !CreateDummyBlockTextureArrays() ||
        !CreateDescriptorHeaps() ||
        !CreateRootSignaturesAndPsos(bytecodes) ||
        !CreateCommandSignature()) {
        Shutdown();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mAllocMutex);
        mQuadAllocator.Reset(mConfig.maxQuads);
        mSubchunkMap.clear();
        mCustomFallbackSet.clear();
        mTranslucentSubchunkSet.clear();
        mActiveTranslucentSubchunks.store(0u, std::memory_order_relaxed);
        mFreeSlots.clear();
        mPendingUploads.clear();
        mRetiredQuads.clear();
        mRetiredSlots.clear();
        mSlotHighWater = 0u;
    }

    mInitialized = true;
    return true;
}

void GpuDrivenTerrain::Shutdown() noexcept {
    mInitialized = false;
    ReleaseHiZResources();
    mBlockAlbedoArray.Reset();
    mBlockMersArray.Reset();
    mDummyBlockArray.Reset();
    for (auto& a : mBoundLiveAtlas) a.Reset();
    mBlockTileCount          = 0u;
    mBlockAtlasRows          = 0u;
    mUploadedBlockAtlasEpoch = 0u;
    mDeferredHiZReleases.clear();

    if (mStagingBuf && mMappedStaging != nullptr) {
        mStagingBuf->Unmap(0u, nullptr);
        mMappedStaging = nullptr;
    }
    if (mCullCbUpload && mMappedCullCb != nullptr) {
        mCullCbUpload->Unmap(0u, nullptr);
        mMappedCullCb = nullptr;
    }
    if (mFrameCbUpload && mMappedFrameCb != nullptr) {
        mFrameCbUpload->Unmap(0u, nullptr);
        mMappedFrameCb = nullptr;
    }

    mBlitDsvHeap.Reset();
    mSrvUavHeap.Reset();
    mFrameCbUpload.Reset();
    mCullCbUpload.Reset();
    mStagingBuf.Reset();
    mZeroCounterUpload.Reset();
    mIndirectCountBuf.Reset();
    mIndirectArgsBuf.Reset();
    mSubchunkDescBuf.Reset();
    mQuadArenaBuf.Reset();

    mCommandSignature.Reset();
    mDepthBlitPso.Reset();
    mDepthBlitRootSig.Reset();
    mTerrainPso.Reset();
    mTerrainOpaquePso.Reset();
    mTerrainTransPso.Reset();
    mLastActiveHighWater = 0u;
    mTerrainRootSig.Reset();
    mHiZPso.Reset();
    mHiZRootSig.Reset();
    mCullPso.Reset();
    mCullRootSig.Reset();
    mDevice.Reset();

    std::lock_guard<std::mutex> lk(mAllocMutex);
    mSubchunkMap.clear();
    mCustomFallbackSet.clear();
    mTranslucentSubchunkSet.clear();
    mActiveTranslucentSubchunks.store(0u, std::memory_order_relaxed);
    mFreeSlots.clear();
    mPendingUploads.clear();
    mRetiredQuads.clear();
    mRetiredSlots.clear();
    mQuadAllocator.Reset(0u);
    mSlotHighWater = 0u;
}

bool GpuDrivenTerrain::CreateCoreBuffers() noexcept {
    constexpr uint64_t kIndirectDrawCmdBytes = sizeof(uint32_t) + sizeof(D3D12_DRAW_ARGUMENTS);
    const uint64_t arenaBytes    = static_cast<uint64_t>(mConfig.maxQuads) * sizeof(TerrainQuad);
    const uint64_t descBytes     = static_cast<uint64_t>(mConfig.maxSubchunkSlots) * sizeof(SubchunkGpuDesc);
    const uint64_t indirectBytes = static_cast<uint64_t>(mConfig.maxSubchunkSlots) * kIndirectDrawCmdBytes;
    const uint64_t stagingBytes  = (std::max)(static_cast<uint64_t>(mConfig.stagingRingBytes), 1024ull * 1024ull);

    if (!CreateBufferResource(mDevice.Get(), arenaBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mQuadArenaBuf)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), descBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mSubchunkDescBuf)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), indirectBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, mIndirectArgsBuf)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), 4096ull, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, mIndirectCountBuf)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), 256ull, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, mZeroCounterUpload)) {
        return false;
    }
    {
        void* zPtr = nullptr;
        D3D12_RANGE r{ 0u, 0u };
        if (FAILED(mZeroCounterUpload->Map(0u, &r, &zPtr))) return false;
        std::memset(zPtr, 0, 256u);
        mZeroCounterUpload->Unmap(0u, nullptr);
    }

    if (!CreateBufferResource(mDevice.Get(), stagingBytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, mStagingBuf)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), static_cast<uint64_t>(kFrameSlots) * kCullCbSlotBytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, mCullCbUpload)) {
        return false;
    }
    if (!CreateBufferResource(mDevice.Get(), static_cast<uint64_t>(kFrameSlots) * kFrameCbSlotBytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, mFrameCbUpload)) {
        return false;
    }

    D3D12_RANGE readNone{ 0u, 0u };
    if (FAILED(mStagingBuf->Map(0u, &readNone, reinterpret_cast<void**>(&mMappedStaging)))) return false;
    if (FAILED(mCullCbUpload->Map(0u, &readNone, reinterpret_cast<void**>(&mMappedCullCb)))) return false;
    if (FAILED(mFrameCbUpload->Map(0u, &readNone, reinterpret_cast<void**>(&mMappedFrameCb)))) return false;

    mIndirectArgsState  = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    mIndirectCountState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    return true;
}

bool GpuDrivenTerrain::CreateCommandSignature() noexcept {
    if (!mTerrainRootSig) return false;
    D3D12_INDIRECT_ARGUMENT_DESC argDescs[2]{};
    argDescs[0].Type                             = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    argDescs[0].Constant.RootParameterIndex      = 2u; // b1, space0 (g_DrawSubchunkSlot)
    argDescs[0].Constant.DestOffsetIn32BitValues = 0u;
    argDescs[0].Constant.Num32BitValuesToSet     = 1u;
    argDescs[1].Type                             = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;

    D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
    sigDesc.ByteStride       = sizeof(uint32_t) + sizeof(D3D12_DRAW_ARGUMENTS);
    sigDesc.NumArgumentDescs = 2u;
    sigDesc.pArgumentDescs   = argDescs;
    sigDesc.NodeMask         = 0u;

    return SUCCEEDED(mDevice->CreateCommandSignature(
        &sigDesc, mTerrainRootSig.Get(), IID_PPV_ARGS(mCommandSignature.ReleaseAndGetAddressOf())
    ));
}

bool GpuDrivenTerrain::CreateDescriptorHeaps() noexcept {
    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = kFrameSlots * kDescriptorsPerSlot;
    srvDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(mDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(mSrvUavHeap.ReleaseAndGetAddressOf())))) {
        return false;
    }
    mSrvUavIncSize = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
    dsvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvDesc.NumDescriptors = kFrameSlots;
    dsvDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(mDevice->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(mBlitDsvHeap.ReleaseAndGetAddressOf())))) {
        return false;
    }
    mDsvIncSize = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return true;
}

bool GpuDrivenTerrain::CreateRootSignaturesAndPsos(const TerrainShaderBytecodes* bytecodes) noexcept {
    // 1. CSCullChunks Root Signature: b0 (Root CBV), table(t0..t1), table(u0)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors                    = 2u;
        srvRange.BaseShaderRegister                = 0u;
        srvRange.RegisterSpace                     = 0u;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors                    = 1u;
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

        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        if (FAILED(mDevice->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mCullRootSig)))) return false;

        const void* defData  = nullptr;
        size_t      defBytes = 0u;
#if VPT_HAS_TERRAIN_CULL_DXIL
        defData  = kTerrainCullDXIL;
        defBytes = sizeof(kTerrainCullDXIL);
#endif
        const D3D12_SHADER_BYTECODE cs = PickBytecode(bytecodes ? &bytecodes->cullCs : nullptr, defData, defBytes);
        if (cs.pShaderBytecode != nullptr && cs.BytecodeLength > 0u) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = mCullRootSig.Get();
            pso.CS             = cs;
            if (FAILED(mDevice->CreateComputePipelineState(&pso, IID_PPV_ARGS(&mCullPso)))) return false;
        }
    }

    // 2. CSBuildHiZ Root Signature (space1): 8 DWORD root constants (b0, space1), table(t0, space1), table(u0, space1)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors                    = 1u;
        srvRange.BaseShaderRegister                = 0u;
        srvRange.RegisterSpace                     = 1u;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors                    = 1u;
        uavRange.BaseShaderRegister                = 0u;
        uavRange.RegisterSpace                     = 1u;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0u;
        params[0].Constants.RegisterSpace  = 1u;
        params[0].Constants.Num32BitValues = 8u;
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

        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        if (FAILED(mDevice->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mHiZRootSig)))) return false;

        const void* defData  = nullptr;
        size_t      defBytes = 0u;
#if VPT_HAS_TERRAIN_HIZ_DXIL
        defData  = kTerrainHiZDXIL;
        defBytes = sizeof(kTerrainHiZDXIL);
#endif
        const D3D12_SHADER_BYTECODE cs = PickBytecode(bytecodes ? &bytecodes->hizCs : nullptr, defData, defBytes);
        if (cs.pShaderBytecode != nullptr && cs.BytecodeLength > 0u) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = mHiZRootSig.Get();
            pso.CS             = cs;
            if (FAILED(mDevice->CreateComputePipelineState(&pso, IID_PPV_ARGS(&mHiZPso)))) return false;
        }
    }

    // 3. VSTerrain/PSTerrain Root Signature: b0 (Root CBV), table(t0..t4), 2 static samplers (s0=point, s1=linear)
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors                    = 5u;
        srvRange.BaseShaderRegister                = 0u;
        srvRange.RegisterSpace                     = 0u;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0u;
        params[0].Descriptor.RegisterSpace  = 0u;
        params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1u;
        params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
        params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants.ShaderRegister = 1u; // b1, space0 (g_DrawSubchunkSlot)
        params[2].Constants.RegisterSpace  = 0u;
        params[2].Constants.Num32BitValues = 1u;
        params[2].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;

        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        samplers[0].Filter           = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[0].AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[0].AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[0].AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[0].MaxLOD           = D3D12_FLOAT32_MAX;
        samplers[0].ShaderRegister   = 0u;
        samplers[0].RegisterSpace    = 0u;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        samplers[1]                  = samplers[0];
        samplers[1].Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[1].ShaderRegister   = 1u;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters     = 3u;
        rsDesc.pParameters       = params;
        rsDesc.NumStaticSamplers = 2u;
        rsDesc.pStaticSamplers   = samplers;

        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        if (FAILED(mDevice->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mTerrainRootSig)))) return false;

        const void* vsData = nullptr; size_t vsBytes = 0u;
        const void* psData = nullptr; size_t psBytes = 0u;
#if VPT_HAS_TERRAIN_RENDER_VS_DXIL
        vsData  = kTerrainRenderVSDXIL;
        vsBytes = sizeof(kTerrainRenderVSDXIL);
#endif
#if VPT_HAS_TERRAIN_RENDER_PS_DXIL
        psData  = kTerrainRenderPSDXIL;
        psBytes = sizeof(kTerrainRenderPSDXIL);
#endif
        const D3D12_SHADER_BYTECODE vs = PickBytecode(bytecodes ? &bytecodes->terrainVs : nullptr, vsData, vsBytes);
        const D3D12_SHADER_BYTECODE ps = PickBytecode(bytecodes ? &bytecodes->terrainPs : nullptr, psData, psBytes);

        if (vs.pShaderBytecode != nullptr && vs.BytecodeLength > 0u &&
            ps.pShaderBytecode != nullptr && ps.BytecodeLength > 0u) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = mTerrainRootSig.Get();
            pso.VS             = vs;
            pso.PS             = ps;
            pso.BlendState.AlphaToCoverageEnable  = FALSE;
            pso.BlendState.IndependentBlendEnable = FALSE;
            for (UINT i = 0u; i < 5u; ++i) {
                pso.BlendState.RenderTarget[i].BlendEnable           = FALSE;
                pso.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }
            pso.SampleMask                        = UINT_MAX;
            pso.RasterizerState.FillMode          = D3D12_FILL_MODE_SOLID;
            pso.RasterizerState.CullMode          = D3D12_CULL_MODE_BACK;
            pso.RasterizerState.FrontCounterClockwise = FALSE;
            pso.RasterizerState.DepthClipEnable   = TRUE;

            // Reverse-Z D32_FLOAT (1.0 near, 0.0 far -> GREATER_EQUAL)
            pso.DepthStencilState.DepthEnable     = TRUE;
            pso.DepthStencilState.DepthWriteMask  = D3D12_DEPTH_WRITE_MASK_ALL;
            pso.DepthStencilState.DepthFunc       = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            pso.DepthStencilState.StencilEnable   = FALSE;

            pso.PrimitiveTopologyType             = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso.NumRenderTargets                  = 5u;
            pso.RTVFormats[0]                     = DXGI_FORMAT_R8G8B8A8_UNORM;     // colortex1
            pso.RTVFormats[1]                     = DXGI_FORMAT_R8G8B8A8_UNORM;     // colortex2
            pso.RTVFormats[2]                     = DXGI_FORMAT_R16G16B16A16_FLOAT; // colortex3
            pso.RTVFormats[3]                     = DXGI_FORMAT_R16G16_FLOAT;       // colortex4
            pso.RTVFormats[4]                     = DXGI_FORMAT_R16G16B16A16_UINT;  // semanticMat
            pso.DSVFormat                         = DXGI_FORMAT_D32_FLOAT;
            pso.SampleDesc.Count                  = 1u;

            if (FAILED(mDevice->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&mTerrainPso)))) return false;

            // Opaque-only split PSO (culls translucent quads in VSTerrainOpaque)
            D3D12_GRAPHICS_PIPELINE_STATE_DESC opqPso = pso;
            opqPso.VS = D3D12_SHADER_BYTECODE{ kTerrainRenderOpaqueVSDXIL, sizeof(kTerrainRenderOpaqueVSDXIL) };
            const HRESULT hrOpq = mDevice->CreateGraphicsPipelineState(&opqPso, IID_PPV_ARGS(&mTerrainOpaquePso));
            if (FAILED(hrOpq)) {
                mTerrainOpaquePso.Reset();
            }

            // Translucent-only split PSO -> c6 (RGBA8) + c7 (RGBA16F) + Reverse-Z transDepth (D32F)
            D3D12_GRAPHICS_PIPELINE_STATE_DESC trPso = pso;
            trPso.VS               = D3D12_SHADER_BYTECODE{ kTerrainRenderTransVSDXIL, sizeof(kTerrainRenderTransVSDXIL) };
            trPso.PS               = D3D12_SHADER_BYTECODE{ kTerrainRenderTransPSDXIL, sizeof(kTerrainRenderTransPSDXIL) };
            trPso.NumRenderTargets = 2u;
            trPso.RTVFormats[0]    = DXGI_FORMAT_R8G8B8A8_UNORM;
            trPso.RTVFormats[1]    = DXGI_FORMAT_R16G16B16A16_FLOAT;
            trPso.RTVFormats[2]    = DXGI_FORMAT_UNKNOWN;
            trPso.RTVFormats[3]    = DXGI_FORMAT_UNKNOWN;
            trPso.RTVFormats[4]    = DXGI_FORMAT_UNKNOWN;
            const HRESULT hrTr = mDevice->CreateGraphicsPipelineState(&trPso, IID_PPV_ARGS(&mTerrainTransPso));
            if (FAILED(hrTr)) {
                mTerrainTransPso.Reset();
            }
        }
    }

    // 4. Reverse-Z -> D24_UNORM_S8_UINT Depth Blit Root Signature & PSO
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors                    = 1u;
        srvRange.BaseShaderRegister                = 0u;
        srvRange.RegisterSpace                     = 0u;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0u;
        params[0].Constants.RegisterSpace  = 0u;
        params[0].Constants.Num32BitValues = 8u;
        params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

        params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1u;
        params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
        params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2u;
        rsDesc.pParameters   = params;

        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        if (FAILED(mDevice->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mDepthBlitRootSig)))) return false;

        const void* vsData = nullptr; size_t vsBytes = 0u;
        const void* psData = nullptr; size_t psBytes = 0u;
#if VPT_HAS_TERRAIN_DEPTH_BLIT_VS_DXIL
        vsData  = kTerrainDepthBlitVSDXIL;
        vsBytes = sizeof(kTerrainDepthBlitVSDXIL);
#endif
#if VPT_HAS_TERRAIN_DEPTH_BLIT_PS_DXIL
        psData  = kTerrainDepthBlitPSDXIL;
        psBytes = sizeof(kTerrainDepthBlitPSDXIL);
#endif
        const D3D12_SHADER_BYTECODE vs = PickBytecode(bytecodes ? &bytecodes->depthBlitVs : nullptr, vsData, vsBytes);
        const D3D12_SHADER_BYTECODE ps = PickBytecode(bytecodes ? &bytecodes->depthBlitPs : nullptr, psData, psBytes);

        if (vs.pShaderBytecode != nullptr && vs.BytecodeLength > 0u &&
            ps.pShaderBytecode != nullptr && ps.BytecodeLength > 0u) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature                  = mDepthBlitRootSig.Get();
            pso.VS                              = vs;
            pso.PS                              = ps;
            pso.SampleMask                      = UINT_MAX;
            pso.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
            pso.RasterizerState.CullMode        = D3D12_CULL_MODE_NONE;
            pso.RasterizerState.DepthClipEnable = FALSE;

            pso.DepthStencilState.DepthEnable    = TRUE;
            pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_ALWAYS;
            pso.DepthStencilState.StencilEnable  = FALSE;

            pso.PrimitiveTopologyType            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso.NumRenderTargets                 = 0u;
            pso.DSVFormat                        = DXGI_FORMAT_D24_UNORM_S8_UINT;
            pso.SampleDesc.Count                 = 1u;

            if (FAILED(mDevice->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&mDepthBlitPso)))) return false;
        }
    }

    return true;
}

void GpuDrivenTerrain::ReleaseHiZResources() noexcept {
    mHiZTex[0].Reset();
    mHiZTex[1].Reset();
    mHiZState[0]     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    mHiZState[1]     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    mHiZWidth        = 0u;
    mHiZHeight       = 0u;
    mHiZMipCount     = 0u;
    mCurrHiZIdx      = 0u;
    mHasPrevHiZValid = false;
}

bool GpuDrivenTerrain::EnsureHiZResources(uint32_t width, uint32_t height) noexcept {
    if (mDevice == nullptr || width == 0u || height == 0u) {
        return false;
    }
    const uint32_t hizW = (std::max)(width / 2u, 1u);
    const uint32_t hizH = (std::max)(height / 2u, 1u);
    if (mHiZTex[0] != nullptr && mHiZTex[1] != nullptr && mHiZWidth == hizW && mHiZHeight == hizH) {
        return true;
    }

    if (mHiZTex[0] != nullptr) {
        mDeferredHiZReleases.emplace_back(std::move(mHiZTex[0]), 6u);
    }
    if (mHiZTex[1] != nullptr) {
        mDeferredHiZReleases.emplace_back(std::move(mHiZTex[1]), 6u);
    }
    mHiZState[0]     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    mHiZState[1]     = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    mHiZWidth        = 0u;
    mHiZHeight       = 0u;
    mHiZMipCount     = 0u;
    mCurrHiZIdx      = 0u;
    mHasPrevHiZValid = false;

    uint32_t mipCount = 1u;
    uint32_t maxDim   = (std::max)(hizW, hizH);
    while (maxDim > 1u && mipCount < kMaxHiZMips) {
        maxDim >>= 1u;
        ++mipCount;
    }

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width              = hizW;
    desc.Height             = hizH;
    desc.DepthOrArraySize   = 1u;
    desc.MipLevels          = static_cast<UINT16>(mipCount);
    desc.Format             = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc.Count   = 1u;
    desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    for (uint32_t i = 0u; i < 2u; ++i) {
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                IID_PPV_ARGS(mHiZTex[i].ReleaseAndGetAddressOf())))) {
            ReleaseHiZResources();
            return false;
        }
        mHiZState[i] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }

    mHiZWidth        = hizW;
    mHiZHeight       = hizH;
    mHiZMipCount     = mipCount;
    mCurrHiZIdx      = 0u;
    mHasPrevHiZValid = false;
    return true;
}

// ============================================================================
// Subchunk Slot Allocator & Staging Queue
// ============================================================================
uint32_t GpuDrivenTerrain::AcquireSubchunkSlotLocked() noexcept {
    if (!mFreeSlots.empty()) {
        const uint32_t slot = mFreeSlots.back();
        mFreeSlots.pop_back();
        return slot;
    }
    if (mSlotHighWater < mConfig.maxSubchunkSlots) {
        return mSlotHighWater++;
    }
    return 0xFFFFFFFFu;
}

bool GpuDrivenTerrain::QueueSubchunkUpload(
    const dxr::SubchunkKey&  key,
    std::vector<TerrainQuad> quads,
    float                    boundsMinY,
    float                    boundsMaxY,
    uint32_t                 subchunkFlags,
    uint64_t                 currentFenceValue
) noexcept {
    if (!mInitialized) return false;
    PendingSubchunkUpload item{};
    item.key         = key;
    item.quads       = std::move(quads);
    item.boundsMinY  = (std::clamp)(boundsMinY, 0.0f, 16.0f);
    item.boundsMaxY  = (std::clamp)(boundsMaxY, item.boundsMinY + 0.0625f, 16.0f);
    item.flags       = subchunkFlags | kSubchunkFlagActive;
    item.isRemove    = item.quads.empty();
    item.retireFence = currentFenceValue;

    std::lock_guard<std::mutex> lk(mAllocMutex);
    if ((subchunkFlags & kSubchunkFlagCustomFallback) != 0u) {
        mCustomFallbackSet.insert(key);
    } else {
        mCustomFallbackSet.erase(key);
    }
    if (!item.isRemove && (subchunkFlags & (kSubchunkFlagHasWater | kSubchunkFlagHasGlass)) != 0u) {
        mTranslucentSubchunkSet.insert(key);
    } else {
        mTranslucentSubchunkSet.erase(key);
    }
    mActiveTranslucentSubchunks.store(static_cast<uint32_t>(mTranslucentSubchunkSet.size()), std::memory_order_relaxed);
    mPendingUploads.push_back(std::move(item));
    return true;
}

bool GpuDrivenTerrain::CreateDummyBlockTextureArrays() noexcept {
    if (mDevice == nullptr) return false;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width            = 1ull;
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return SUCCEEDED(mDevice->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
        IID_PPV_ARGS(mDummyBlockArray.ReleaseAndGetAddressOf())
    ));
}

void GpuDrivenTerrain::SyncBlockTextureArrays(ID3D12GraphicsCommandList* cmdList) noexcept {
    if (!mInitialized || mDevice == nullptr || cmdList == nullptr) return;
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
    if (sHostV3 == nullptr || sHostV3->GetBlockTextureAtlasV3 == nullptr) return;

    const uint8_t* albRgba = nullptr;
    const uint8_t* merRgba = nullptr;
    uint32_t tileSize  = 0u;
    uint32_t tileCount = 0u;
    uint32_t epoch     = 0u;
    if (sHostV3->GetBlockTextureAtlasV3(&albRgba, &merRgba, &tileSize, &tileCount, &epoch) == 0 ||
        albRgba == nullptr || merRgba == nullptr || tileSize == 0u || tileCount <= 1u || tileCount > 8192u) {
        return;
    }
    if (epoch == mUploadedBlockAtlasEpoch && mBlockAlbedoArray != nullptr && mBlockMersArray != nullptr) {
        return;
    }

    constexpr uint32_t kAtlasCols = 64u;
    const uint32_t atlasRows = (tileCount + kAtlasCols - 1u) / kAtlasCols;
    const uint32_t atlasW    = kAtlasCols * tileSize;
    const uint32_t atlasH    = atlasRows * tileSize;

    D3D12_HEAP_PROPERTIES hpDef{};
    hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width            = atlasW;
    texDesc.Height           = atlasH;
    texDesc.DepthOrArraySize = 1u;
    texDesc.MipLevels        = 1u;
    texDesc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1u;
    texDesc.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    Microsoft::WRL::ComPtr<ID3D12Resource> newAlb;
    Microsoft::WRL::ComPtr<ID3D12Resource> newMer;
    if (FAILED(mDevice->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&newAlb))) ||
        FAILED(mDevice->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&newMer)))) {
        return;
    }

    const uint32_t rowBytes     = atlasW * 4u;
    const uint32_t rowPitch     = (rowBytes + 255u) & ~255u;
    const uint64_t texUpBytes   = (static_cast<uint64_t>(rowPitch) * atlasH + 511ull) & ~511ull;
    const uint64_t totalUpBytes = texUpBytes * 2ull;

    Microsoft::WRL::ComPtr<ID3D12Resource> upBuf;
    if (!CreateBufferResource(mDevice.Get(), totalUpBytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf)) {
        return;
    }
    uint8_t* mapped = nullptr;
    D3D12_RANGE noRead{ 0u, 0u };
    if (FAILED(upBuf->Map(0u, &noRead, reinterpret_cast<void**>(&mapped))) || mapped == nullptr) {
        return;
    }

    auto uploadTiled2D = [&](const uint8_t* srcTiles, uint64_t dstBufBase, ID3D12Resource* dstTex) {
        uint8_t* basePtr = mapped + dstBufBase;
        std::memset(basePtr, 0, static_cast<size_t>(rowPitch) * atlasH);
        const uint32_t tileRowBytes = tileSize * 4u;
        for (uint32_t s = 0u; s < tileCount; ++s) {
            const uint32_t tx = s & (kAtlasCols - 1u);
            const uint32_t ty = s / kAtlasCols;
            const uint8_t* srcTile = srcTiles + static_cast<size_t>(s) * tileSize * tileRowBytes;
            for (uint32_t y = 0u; y < tileSize; ++y) {
                uint8_t* dstRow = basePtr + static_cast<size_t>(ty * tileSize + y) * rowPitch + static_cast<size_t>(tx) * tileRowBytes;
                std::memcpy(dstRow, srcTile + static_cast<size_t>(y) * tileRowBytes, tileRowBytes);
            }
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource        = dstTex;
        dstLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource                          = upBuf.Get();
        srcLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Offset             = dstBufBase;
        srcLoc.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        srcLoc.PlacedFootprint.Footprint.Width    = atlasW;
        srcLoc.PlacedFootprint.Footprint.Height   = atlasH;
        srcLoc.PlacedFootprint.Footprint.Depth    = 1u;
        srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
        cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    };

    uploadTiled2D(albRgba, 0ull, newAlb.Get());
    uploadTiled2D(merRgba, texUpBytes, newMer.Get());
    upBuf->Unmap(0u, nullptr);

    D3D12_RESOURCE_BARRIER bar[2]{};
    bar[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar[0].Transition.pResource   = newAlb.Get();
    bar[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bar[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    bar[1]                        = bar[0];
    bar[1].Transition.pResource   = newMer.Get();
    cmdList->ResourceBarrier(2u, bar);

    {
        std::lock_guard<std::mutex> lk(mAllocMutex);
        if (mBlockAlbedoArray) mDeferredHiZReleases.emplace_back(std::move(mBlockAlbedoArray), 6u);
        if (mBlockMersArray)   mDeferredHiZReleases.emplace_back(std::move(mBlockMersArray), 6u);
        mDeferredHiZReleases.emplace_back(std::move(upBuf), 6u);
    }
    mBlockAlbedoArray        = std::move(newAlb);
    mBlockMersArray          = std::move(newMer);
    mBlockTileCount          = tileCount;
    mBlockAtlasRows          = atlasRows;
    mUploadedBlockAtlasEpoch = epoch;

    char msg[240]{};
    std::snprintf(
        msg, sizeof(msg),
        "[SIMPLE_TEX_ATLAS] Uploaded uncapped active-pack block atlas: epoch=%u tiles=%u (%ux%u, %u rows, %.2f MB VRAM)",
        epoch, tileCount, atlasW, atlasH, atlasRows,
        static_cast<double>(atlasW) * atlasH * 8.0 / (1024.0 * 1024.0)
    );
    core::AsyncLogger::Instance().LogCalibration(msg);
}

bool GpuDrivenTerrain::QueueSubchunkFromMesh(
    const dxr::SubchunkKey&      key,
    const dxr::SubchunkMeshData& mesh,
    uint64_t                     currentFenceValue
) noexcept {
    if (!mInitialized) return false;

    std::vector<TerrainQuad> quads;
    float minY = 16.0f;
    float maxY = 0.0f;
    uint32_t scFlags = 0u;

    // Exact 64-material Minecraft palette matching StandaloneChunkStreamer::resolveMat64 (0x00RRGGBB)
    static constexpr uint32_t kMat64Rgb[64] = {
        0x808080u, 0x4E7A32u, 0x2B6CB0u, 0x62963Eu, 0x866043u, 0xEAECEEu, 0x3B3D42u, 0x7A7A7Au,
        0x878787u, 0xA88754u, 0x6B5135u, 0xC06B4Fu, 0xDBD3A0u, 0x9E5B47u, 0xA678A8u, 0xB8E0D8u,
        0xF4C562u, 0xE86320u, 0x49D6E0u, 0x7A3BB8u, 0xC42820u, 0x6FA082u, 0x2B6CB0u, 0x2A4BA0u,
        0xF0CA48u, 0xD8D8D8u, 0xECECECu, 0xA8A8A8u, 0x5A5D62u, 0x24262Au, 0x6E492Eu, 0xB0322Au,
        0xDE7428u, 0xE8C838u, 0x74BC2Au, 0x4D6E28u, 0x2B8894u, 0x58A8D8u, 0x344CA8u, 0x7D3CB0u,
        0xB844A8u, 0xE48EA8u, 0x3B5E32u, 0x688A48u, 0xEFA9C4u, 0x7A827Au, 0x4E783Au, 0x6C4E32u,
        0xB46638u, 0x7A3634u, 0xE2B2ACu, 0x76324Cu, 0x2C7E76u, 0xC8BEB4u, 0xA07862u, 0x52A288u,
        0x58D0C8u, 0x32C460u, 0xBA6830u, 0x6E3232u, 0xC8B248u, 0xC8B884u, 0x8E7458u, 0x2E4A48u
    };

    auto appendSlice = [&](const dxr::GeometrySliceData& slice, uint8_t defaultSliceFlags) {
        if (slice.Empty()) return;
        const size_t idxCount  = slice.indices.size();
        const size_t vertCount = slice.vertices.size();
        const size_t metaCount = slice.quadMeta.size();

        for (size_t i = 0u; i + 5u < idxCount; i += 6u) {
            const size_t quadIdx = i / 6u;
            const bool hasMeta   = (quadIdx < metaCount);
            const dxr::SimpleQuadMeta meta = hasMeta ? slice.quadMeta[quadIdx] : dxr::SimpleQuadMeta{};
            if (hasMeta && (meta.tileFlags & dxr::kSimpleMetaFlagSkipSimpleRaster) != 0u) {
                continue; // Let Mojang's native animated block entities (chests/shulkers/pots/beds) render cleanly!
            }

            const uint32_t i0 = slice.indices[i + 0u];
            const uint32_t i1 = slice.indices[i + 1u];
            const uint32_t i2 = slice.indices[i + 2u];
            const uint32_t i5 = slice.indices[i + 5u];
            if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount || i5 >= vertCount) {
                continue;
            }
            const auto& v0 = slice.vertices[i0];
            const auto& v1 = slice.vertices[i1];
            const auto& v2 = slice.vertices[i2];
            const auto& v3 = slice.vertices[i5];

            float p0[3] = { v0.position[0], v0.position[1], v0.position[2] };
            float p1[3] = { v1.position[0], v1.position[1], v1.position[2] };
            float p2[3] = { v2.position[0], v2.position[1], v2.position[2] };
            float p3[3] = { v3.position[0], v3.position[1], v3.position[2] };

            const uint32_t pnf = v0.packedNormalFlags;
            const int8_t nxS = static_cast<int8_t>(pnf & 0xFFu);
            const int8_t nyS = static_cast<int8_t>((pnf >> 8u) & 0xFFu);
            const int8_t nzS = static_cast<int8_t>((pnf >> 16u) & 0xFFu);
            const uint8_t matId = static_cast<uint8_t>((pnf >> 24u) & 0x3Fu);

            const bool isGlassQuad = hasMeta
                ? ((meta.tileFlags & dxr::kSimpleMetaFlagGlass) != 0u)
                : (((defaultSliceFlags & kTerrainQuadFlagWater) != 0u) && (v0.uv[0] < -0.5f));
            const bool isWaterQuad = hasMeta
                ? ((meta.tileFlags & dxr::kSimpleMetaFlagWater) != 0u)
                : (((defaultSliceFlags & kTerrainQuadFlagWater) != 0u) && !isGlassQuad);
            const bool isCrossQuad = hasMeta
                ? ((meta.tileFlags & dxr::kSimpleMetaFlagCrossQuad) != 0u)
                : ((std::abs(static_cast<int>(nxS)) > 40 && std::abs(static_cast<int>(nzS)) > 40));
            const bool isFoliageQuad = hasMeta
                ? ((meta.tileFlags & dxr::kSimpleMetaFlagFoliage) != 0u)
                : ((defaultSliceFlags & kTerrainQuadFlagFoliage) != 0u);
            const bool isCutoutQuad = hasMeta
                ? ((meta.tileFlags & dxr::kSimpleMetaFlagCutout) != 0u)
                : ((defaultSliceFlags & kTerrainQuadFlagCutout) != 0u);

            // Water heights (0.875 source, sloped 1..7 flowing, 1.0 falling) are authored directly by StandaloneChunkStreamer.

            minY = (std::min)({ minY, p0[1], p1[1], p2[1], p3[1] });
            maxY = (std::max)({ maxY, p0[1], p1[1], p2[1], p3[1] });

            // Compute geometric cross (p1 - p0) x (p2 - p0).
            // With FrontCounterClockwise=FALSE (CW front) in Bedrock's RH view space, outward front-facing quads
            // MUST satisfy dot((p1 - p0) x (p2 - p0), faceN) < 0.
            const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
            const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
            const float cx  = e1y * e2z - e1z * e2y;
            const float cy  = e1z * e2x - e1x * e2z;
            const float cz  = e1x * e2y - e1y * e2x;
            const float fnx = static_cast<float>(nxS) * (1.0f / 127.0f);
            const float fny = static_cast<float>(nyS) * (1.0f / 127.0f);
            const float fnz = static_cast<float>(nzS) * (1.0f / 127.0f);
            const float windDot = cx * fnx + cy * fny + cz * fnz;

            uint32_t effNorm24 = pnf & 0x00FFFFFFu;
            if (isCrossQuad) {
                // EmitCrossQuadFlora emits both front and back faces explicitly; keep emitted winding,
                // and flip the back-facing quad's lighting normal so both sides receive sun/sky lighting.
                if (windDot > 0.0f) {
                    const uint32_t invX = static_cast<uint8_t>(static_cast<int8_t>(-nxS));
                    const uint32_t invY = static_cast<uint8_t>(static_cast<int8_t>(-nyS));
                    const uint32_t invZ = static_cast<uint8_t>(static_cast<int8_t>(-nzS));
                    effNorm24 = invX | (invY << 8u) | (invZ << 16u);
                }
            } else if (windDot > 0.0f) {
                // Swap p1 <-> p3 so quad winding is strictly CW front-facing for FrontCounterClockwise=FALSE
                std::swap(p1[0], p3[0]);
                std::swap(p1[1], p3[1]);
                std::swap(p1[2], p3[2]);
            }

            uint8_t qFlags = 0u;
            if (isCutoutQuad)  qFlags |= static_cast<uint8_t>(kTerrainQuadFlagCutout);
            if (isWaterQuad)   qFlags |= static_cast<uint8_t>(kTerrainQuadFlagWater);
            if (isFoliageQuad) qFlags |= static_cast<uint8_t>(kTerrainQuadFlagFoliage);
            if (isGlassQuad)   qFlags |= static_cast<uint8_t>(kTerrainQuadFlagGlass);
            if (isCrossQuad)   qFlags |= static_cast<uint8_t>(kTerrainQuadFlagCrossUv);
            if (hasMeta && (meta.tileFlags & dxr::kSimpleMetaFlagBiomeTint) != 0u) {
                qFlags |= static_cast<uint8_t>(kTerrainQuadFlagBiomeTint);
            }
            if (hasMeta && (meta.tileFlags & dxr::kSimpleMetaFlagHasMers) != 0u) {
                qFlags |= static_cast<uint8_t>(kTerrainQuadFlagHasMers);
            }
            const uint16_t tileId16 = (hasMeta && !isWaterQuad) ? meta.tileId : 0u;
            if (tileId16 > 0u) {
                qFlags |= static_cast<uint8_t>(kTerrainQuadFlagHasTile);
            }

            // Fallback PBR from exact StandaloneChunkStreamer ipbrClass (used when !HAS_MERS)
            const uint8_t ipbr       = hasMeta ? static_cast<uint8_t>(meta.ipbrClass & 0x7Fu) : 0u;
            const bool    alphaTint  = hasMeta && ((meta.ipbrClass & dxr::kSimpleMetaIpbrAlphaTintBit) != 0u);
            uint8_t extraFlags8      = hasMeta ? static_cast<uint8_t>((meta.tintRgb24 >> 24u) & 0xFFu) : 0u;
            if (alphaTint) extraFlags8 |= static_cast<uint8_t>(kTerrainQuadExtraAlphaTint);

            uint8_t rough8 = 204u;
            uint8_t metal4 = 0u;
            uint8_t emis4  = 0u;
            uint8_t sss4   = 0u;
            const bool hasMersTile = ((qFlags & kTerrainQuadFlagHasMers) != 0u);

            if (isWaterQuad) {
                rough8 = 14u; metal4 = 0u; sss4 = 0u; emis4 = 0u;
            } else if (isGlassQuad) {
                rough8 = 22u; metal4 = 0u; sss4 = 0u; emis4 = 0u;
            } else if (isFoliageQuad || ipbr == 1u || ipbr == 64u || matId == 42u || matId == 43u || matId == 44u) {
                rough8 = 204u; sss4 = 10u;
            } else if (ipbr == 28u || ipbr == 30u || matId == 11u || matId == 24u || matId == 25u || matId == 54u || matId == 56u || matId == 57u || matId == 58u) {
                metal4 = 13u; rough8 = 64u;
            } else if (ipbr == 31u || ipbr == 32u || matId == 21u || matId == 22u || matId == 23u) {
                rough8 = 72u;
            } else if (ipbr == 38u) {
                rough8 = 178u; // Wood/planks (incl. extinguished campfires — strictly emis4=0)
            } else if (ipbr == 39u || ipbr == 60u) {
                rough8 = 224u; // Matte wool/dirt/sand/grass
            } else if (ipbr == 4u) {
                // Nether portal glowing purple sheet
                emis4 = 14u; rough8 = 64u;
            } else if (ipbr == 37u) {
                // Glow lichen soft bioluminescent emission
                emis4 = 9u; rough8 = 160u;
            } else if (ipbr == 14u || ipbr == 15u || ipbr == 22u || ipbr == 23u || ipbr == 24u || ipbr == 25u ||
                       ipbr == 54u || ipbr == 57u || ipbr == 58u || ipbr == 63u) {
                // True full-surface emitters (glowstone/sea_lantern/froglight/shroomlight/beacon/lava/portal/fire/end_rod)
                emis4 = 15u; rough8 = 96u;
            } else if (ipbr == 19u || ipbr == 20u || ipbr == 21u || ipbr == 62u) {
                // Model-UV / partial-face emitters: gate per-texel via PSTerrain UV masks or pack MERS
                const bool isUvGated = ((extraFlags8 & kTerrainQuadExtraModelUv) != 0u) ||
                    ((extraFlags8 & (kTerrainQuadExtraLanternBody | kTerrainQuadExtraTorchFlame)) != 0u);
                emis4 = (isUvGated || !hasMersTile) ? 15u : 0u;
                rough8 = 96u;
            } else if ((ipbr >= 16u && ipbr <= 18u) || ipbr == 55u || ipbr == 61u) {
                // Partial-face accent emitters (magma, lit_furnace, redstone_torch, copper_bulb, glowing ores): defer to pack MERS when present
                emis4 = hasMersTile ? 0u : 12u;
                rough8 = 96u;
            }
            // Lantern caps & non-emissive packed model parts (never glowing); body/flame gate emission per-texel in PSTerrain
            if ((extraFlags8 & kTerrainQuadExtraModelUv) != 0u) {
                const uint8_t prof = static_cast<uint8_t>((extraFlags8 >> 2u) & 0x1Fu);
                if (prof == kModelUvEndRodBase || prof == kModelUvTorchUnlit || prof == kModelUvCandleUnlit ||
                    prof == kModelUvFlowerPot || prof == kModelUvTopLeftHalf) {
                    emis4 = 0u;
                } else if (prof == kModelUvEndRod) {
                    emis4 = 15u; rough8 = 64u;
                } else if (prof == kModelUvLightningRod) {
                    emis4 = 0u; metal4 = 13u; rough8 = 82u;
                }
            } else if ((extraFlags8 & kTerrainQuadExtraLanternCap) != 0u) {
                emis4 = 0u; metal4 = 12u; rough8 = 88u;
            }
            // Procedurally tag thin horizontal sheets (carpets, moss carpets, 1-layer snow: v0.uv[0] >= 8191.5)
            // with high subsurface (sss4 = 12) so composite.hlsl applies back-lit thin-block light transmission.
            if (!isWaterQuad && !isGlassQuad && !isCutoutQuad && !isFoliageQuad && v0.uv[0] >= 8191.5f) {
                sss4 = 12u;
            }

            const uint32_t rawRgb24 = hasMeta ? (meta.tintRgb24 & 0x00FFFFFFu) : 0u;
            uint32_t tintRgb24 = (rawRgb24 != 0u)
                ? rawRgb24
                : (isWaterQuad ? 0x2D73D2u : kMat64Rgb[matId]);
            if (tileId16 > 0u && !alphaTint && (qFlags & kTerrainQuadFlagBiomeTint) == 0u && rawRgb24 == 0u) {
                tintRgb24 = 0xFFFFFFu;
            }

            quads.push_back(PackExactTerrainQuad(
                p0, p1, p2, p3,
                effNorm24, qFlags, tileId16,
                rough8, emis4, metal4,
                tintRgb24, sss4, 15u,
                static_cast<uint16_t>(matId), ipbr, extraFlags8
            ));
        }
    };

    appendSlice(mesh.opaque, 0u);
    if (!mesh.cutout.Empty()) {
        scFlags |= kSubchunkFlagHasCutout;
        appendSlice(mesh.cutout, static_cast<uint8_t>(kTerrainQuadFlagCutout | kTerrainQuadFlagFoliage));
    }
    if (!mesh.water.Empty()) {
        scFlags |= kSubchunkFlagHasWater;
        appendSlice(mesh.water, static_cast<uint8_t>(kTerrainQuadFlagWater));
    }

    if (quads.empty()) {
        RemoveSubchunk(key, currentFenceValue);
        return true;
    }
    return QueueSubchunkUpload(key, std::move(quads), minY, maxY, scFlags, currentFenceValue);
}

void GpuDrivenTerrain::RemoveSubchunk(const dxr::SubchunkKey& key, uint64_t retireFenceValue) noexcept {
    if (!mInitialized) return;
    PendingSubchunkUpload item{};
    item.key         = key;
    item.isRemove    = true;
    item.retireFence = retireFenceValue;

    std::lock_guard<std::mutex> lk(mAllocMutex);
    mCustomFallbackSet.erase(key);
    mTranslucentSubchunkSet.erase(key);
    mActiveTranslucentSubchunks.store(static_cast<uint32_t>(mTranslucentSubchunkSet.size()), std::memory_order_relaxed);
    mPendingUploads.push_back(std::move(item));
}

void GpuDrivenTerrain::ClearAllSubchunks(uint64_t retireFenceValue) noexcept {
    std::lock_guard<std::mutex> lk(mAllocMutex);
    mPendingUploads.clear();
    mCustomFallbackSet.clear();
    mTranslucentSubchunkSet.clear();
    mActiveTranslucentSubchunks.store(0u, std::memory_order_relaxed);
    // Keep mSubchunkMap intact until FlushUploads() executes each isRemove entry so EVERY stale GPU
    // SubchunkGpuDesc slot is zeroed on the GPU and fence-safely retired before new world chunks render!
    mPendingUploads.reserve(mSubchunkMap.size());
    for (const auto& kv : mSubchunkMap) {
        PendingSubchunkUpload clearCmd{};
        clearCmd.key         = kv.first;
        clearCmd.isRemove    = true;
        clearCmd.retireFence = retireFenceValue;
        mPendingUploads.push_back(std::move(clearCmd));
    }
}

void GpuDrivenTerrain::ReclaimRetired(uint64_t completedFenceValue) noexcept {
    std::lock_guard<std::mutex> lk(mAllocMutex);

    size_t writeQ = 0u;
    for (size_t i = 0u; i < mRetiredQuads.size(); ++i) {
        if (mRetiredQuads[i].retireFence <= completedFenceValue) {
            mQuadAllocator.Free(mRetiredQuads[i].range);
        } else {
            mRetiredQuads[writeQ++] = mRetiredQuads[i];
        }
    }
    mRetiredQuads.resize(writeQ);

    size_t writeS = 0u;
    for (size_t i = 0u; i < mRetiredSlots.size(); ++i) {
        if (mRetiredSlots[i].retireFence <= completedFenceValue) {
            mFreeSlots.push_back(mRetiredSlots[i].slotIndex);
        } else {
            mRetiredSlots[writeS++] = mRetiredSlots[i];
        }
    }
    mRetiredSlots.resize(writeS);

    for (auto it = mDeferredHiZReleases.begin(); it != mDeferredHiZReleases.end(); ) {
        if (it->second <= 1u) {
            it = mDeferredHiZReleases.erase(it);
        } else {
            --(it->second);
            ++it;
        }
    }
}

uint32_t GpuDrivenTerrain::FlushUploads(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t                   frameSlot,
    uint64_t                   submitFenceValue,
    const float*               cameraPos
) noexcept {
    if (!mInitialized || cmdList == nullptr || mMappedStaging == nullptr) {
        return 0u;
    }

    SyncBlockTextureArrays(cmdList);

    std::vector<PendingSubchunkUpload> batch;
    {
        std::lock_guard<std::mutex> lk(mAllocMutex);
        if (mPendingUploads.empty()) {
            return 0u;
        }
        batch.swap(mPendingUploads);
    }

    const uint32_t slotIdx       = frameSlot % kFrameSlots;
    const uint32_t slotCapBytes  = (std::max)(mConfig.stagingRingBytes / kFrameSlots, 256u * 1024u);
    const uint32_t slotBaseBytes = slotIdx * slotCapBytes;
    uint32_t       cursor        = 0u;
    uint32_t       uploadedCount = 0u;

    struct CopyOp {
        ID3D12Resource* dstRes;
        uint64_t        dstOff;
        uint64_t        srcOff;
        uint64_t        bytes;
    };
    std::vector<CopyOp> copies;
    copies.reserve(batch.size() * 2u);

    std::vector<PendingSubchunkUpload> deferred;

    {
        std::lock_guard<std::mutex> lk(mAllocMutex);
        for (size_t i = 0u; i < batch.size(); ++i) {
            auto& item = batch[i];
            auto  it   = mSubchunkMap.find(item.key);

            if (item.isRemove) {
                if (it != mSubchunkMap.end()) {
                    const uint32_t descBytes = sizeof(SubchunkGpuDesc);
                    if (cursor + descBytes > slotCapBytes) {
                        deferred.push_back(std::move(item));
                        continue;
                    }
                    SubchunkGpuDesc emptyDesc{};
                    const uint32_t srcOff = slotBaseBytes + cursor;
                    std::memcpy(mMappedStaging + srcOff, &emptyDesc, descBytes);
                    cursor += descBytes;

                    copies.push_back(CopyOp{
                        mSubchunkDescBuf.Get(),
                        static_cast<uint64_t>(it->second.slotIndex) * sizeof(SubchunkGpuDesc),
                        srcOff,
                        descBytes
                    });

                    if (it->second.quadRange.Valid()) {
                        mRetiredQuads.push_back(RetiredQuadRange{ it->second.quadRange, submitFenceValue });
                    }
                    mRetiredSlots.push_back(RetiredSubchunkSlot{ it->second.slotIndex, submitFenceValue });
                    mSubchunkMap.erase(it);
                    ++uploadedCount;
                }
                continue;
            }

            const uint32_t qCount    = static_cast<uint32_t>(item.quads.size());
            const uint32_t quadBytes = qCount * sizeof(TerrainQuad);
            const uint32_t descBytes = sizeof(SubchunkGpuDesc);
            if (cursor + quadBytes + descBytes > slotCapBytes) {
                // Defer remaining items to next frame so render-thread upload stays bounded.
                for (size_t r = i; r < batch.size(); ++r) {
                    deferred.push_back(std::move(batch[r]));
                }
                break;
            }

            uint32_t slot = 0xFFFFFFFFu;
            if (it != mSubchunkMap.end()) {
                slot = it->second.slotIndex;
                if (it->second.quadRange.Valid()) {
                    mRetiredQuads.push_back(RetiredQuadRange{ it->second.quadRange, submitFenceValue });
                }
            } else {
                slot = AcquireSubchunkSlotLocked();
                if (slot == 0xFFFFFFFFu) {
                    deferred.push_back(std::move(item));
                    continue;
                }
            }

            QuadRange newRange = mQuadAllocator.Allocate(qCount);
            if (!newRange.Valid()) {
                // Proactively evict up to 48 farthest subchunks instead of silently dropping nearby coastal chunks!
                if (cameraPos != nullptr && mSubchunkMap.size() > 64u) {
                    std::vector<std::pair<float, dxr::SubchunkKey>> farKeys;
                    farKeys.reserve(mSubchunkMap.size());
                    for (const auto& kv : mSubchunkMap) {
                        if (kv.first == item.key) continue;
                        const float dx = static_cast<float>(kv.first.cx * 16 + 8) - cameraPos[0];
                        const float dy = static_cast<float>(kv.first.cy * 16 + 8) - cameraPos[1];
                        const float dz = static_cast<float>(kv.first.cz * 16 + 8) - cameraPos[2];
                        farKeys.emplace_back(dx * dx + dy * dy + dz * dz, kv.first);
                    }
                    const size_t evCnt = (std::min)(farKeys.size(), static_cast<size_t>(48u));
                    if (evCnt > 0u) {
                        std::partial_sort(
                            farKeys.begin(), farKeys.begin() + static_cast<ptrdiff_t>(evCnt), farKeys.end(),
                            [](const auto& a, const auto& b) { return a.first > b.first; }
                        );
                        for (size_t ei = 0u; ei < evCnt; ++ei) {
                            auto eit = mSubchunkMap.find(farKeys[ei].second);
                            if (eit == mSubchunkMap.end()) continue;
                            if (cursor + sizeof(SubchunkGpuDesc) <= slotCapBytes) {
                                SubchunkGpuDesc emptyDesc{};
                                const uint32_t srcOff = slotBaseBytes + cursor;
                                std::memcpy(mMappedStaging + srcOff, &emptyDesc, sizeof(SubchunkGpuDesc));
                                cursor += sizeof(SubchunkGpuDesc);
                                copies.push_back(CopyOp{
                                    mSubchunkDescBuf.Get(),
                                    static_cast<uint64_t>(eit->second.slotIndex) * sizeof(SubchunkGpuDesc),
                                    srcOff,
                                    sizeof(SubchunkGpuDesc)
                                });
                            }
                            if (eit->second.quadRange.Valid()) {
                                mRetiredQuads.push_back(RetiredQuadRange{ eit->second.quadRange, submitFenceValue });
                            }
                            mRetiredSlots.push_back(RetiredSubchunkSlot{ eit->second.slotIndex, submitFenceValue });
                            mSubchunkMap.erase(eit);
                        }
                    }
                }
                if (it == mSubchunkMap.end()) {
                    mFreeSlots.push_back(slot);
                }
                // Defer to next frame after retired ranges reclaim instead of permanently dropping!
                deferred.push_back(std::move(item));
                continue;
            }

            const uint32_t quadSrcOff = slotBaseBytes + cursor;
            std::memcpy(mMappedStaging + quadSrcOff, item.quads.data(), quadBytes);
            cursor += quadBytes;

            SubchunkGpuDesc desc{};
            desc.origin[0]  = static_cast<float>(item.key.cx * 16);
            desc.origin[1]  = static_cast<float>(item.key.cy * 16);
            desc.origin[2]  = static_cast<float>(item.key.cz * 16);
            desc.quadOffset = newRange.offsetQuads;
            desc.quadCount  = newRange.countQuads;
            desc.flags      = item.flags | kSubchunkFlagActive;
            desc.boundsMinY = item.boundsMinY;
            desc.boundsMaxY = item.boundsMaxY;

            const uint32_t descSrcOff = slotBaseBytes + cursor;
            std::memcpy(mMappedStaging + descSrcOff, &desc, descBytes);
            cursor += descBytes;

            copies.push_back(CopyOp{
                mQuadArenaBuf.Get(),
                static_cast<uint64_t>(newRange.offsetQuads) * sizeof(TerrainQuad),
                quadSrcOff,
                quadBytes
            });
            copies.push_back(CopyOp{
                mSubchunkDescBuf.Get(),
                static_cast<uint64_t>(slot) * sizeof(SubchunkGpuDesc),
                descSrcOff,
                descBytes
            });

            mSubchunkMap[item.key] = SubchunkSlotRecord{ slot, newRange, desc };
            ++uploadedCount;
        }

        if (!deferred.empty()) {
            mPendingUploads.insert(
                mPendingUploads.begin(),
                std::make_move_iterator(deferred.begin()),
                std::make_move_iterator(deferred.end())
            );
        }
    }

    if (copies.empty()) {
        return 0u;
    }

    D3D12_RESOURCE_BARRIER pre[2]{};
    pre[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    pre[0].Transition.pResource   = mQuadArenaBuf.Get();
    pre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    pre[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    pre[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;

    pre[1]                        = pre[0];
    pre[1].Transition.pResource   = mSubchunkDescBuf.Get();
    cmdList->ResourceBarrier(2u, pre);

    for (const auto& c : copies) {
        cmdList->CopyBufferRegion(c.dstRes, c.dstOff, mStagingBuf.Get(), c.srcOff, c.bytes);
    }

    std::swap(pre[0].Transition.StateBefore, pre[0].Transition.StateAfter);
    std::swap(pre[1].Transition.StateBefore, pre[1].Transition.StateAfter);
    cmdList->ResourceBarrier(2u, pre);

    return uploadedCount;
}

// ============================================================================
// GPU Culling + Single-Draw ExecuteIndirect Terrain Rendering
// ============================================================================
bool GpuDrivenTerrain::CullAndRender(
    ID3D12GraphicsCommandList*          cmdList,
    const TerrainRenderTargets&         targets,
    const camera::CameraHistoryTracker& camera,
    const camera::JitterSample&         jitter,
    const TerrainAtlasCapture&          atlasCapture,
    uint32_t                            frameIndex,
    uint32_t                            frameSlot,
    bool                                opaqueOnly
) noexcept {
    if (!mInitialized || cmdList == nullptr || mCullPso == nullptr || mTerrainPso == nullptr ||
        targets.width == 0u || targets.height == 0u) {
        return false;
    }

    uint32_t activeHighWater = 0u;
    {
        std::lock_guard<std::mutex> lk(mAllocMutex);
        activeHighWater = mSlotHighWater;
    }
    mLastActiveHighWater = activeHighWater;
    if (activeHighWater == 0u) {
        return true; // Nothing uploaded yet
    }

    EnsureHiZResources(targets.width, targets.height);

    const uint32_t slotIdx = frameSlot % kFrameSlots;
    const uint32_t prevHiZIdx = 1u - (mCurrHiZIdx & 1u);

    // Build exact camera-relative Reverse-Z unjittered, jittered, and previous ViewProj matrices
    // (terrain_cull.hlsl and terrain_render.hlsl subtract g_CameraPos.xyz before multiplying!)
    float unjRevZ[16]{};
    float prevRevZ[16]{};
    ConvertToReverseZViewProj(camera.RelViewProj(), camera.IsDepthInverted(), unjRevZ);
    ConvertToReverseZViewProj(camera.PrevRelViewProj(), camera.IsDepthInverted(), prevRevZ);

    float jitRevZ[16]{};
    std::memcpy(jitRevZ, unjRevZ, sizeof(jitRevZ));
    // Apply D3D Halton sub-pixel jitter onto NDC X/Y (row-major col0/col1 += jitterNdc * col3)
    const float jx = (targets.width > 0u) ? (2.0f * jitter.xPx / static_cast<float>(targets.width)) : 0.0f;
    const float jy = (targets.height > 0u) ? (-2.0f * jitter.yPx / static_cast<float>(targets.height)) : 0.0f;
    for (uint32_t r = 0u; r < 4u; ++r) {
        jitRevZ[r * 4u + 0u] += jx * unjRevZ[r * 4u + 3u];
        jitRevZ[r * 4u + 1u] += jy * unjRevZ[r * 4u + 3u];
    }

    // 1. Populate TerrainCullCB
    TerrainCullCBData cullCb{};
    std::memcpy(cullCb.viewProj, unjRevZ, sizeof(unjRevZ));
    std::memcpy(cullCb.prevViewProj, prevRevZ, sizeof(prevRevZ));
    ExtractReverseZFrustumPlanes(unjRevZ, cullCb.frustumPlanes);
    cullCb.cameraPos[0]     = camera.CameraPos()[0];
    cullCb.cameraPos[1]     = camera.CameraPos()[1];
    cullCb.cameraPos[2]     = camera.CameraPos()[2];
    cullCb.cameraPos[3]     = camera.NearPlane();
    cullCb.prevCameraPos[0] = camera.PrevCameraPos()[0];
    cullCb.prevCameraPos[1] = camera.PrevCameraPos()[1];
    cullCb.prevCameraPos[2] = camera.PrevCameraPos()[2];
    cullCb.prevCameraPos[3] = camera.FarPlane();
    cullCb.hiZSize[0]       = mHiZWidth;
    cullCb.hiZSize[1]       = mHiZHeight;
    cullCb.hiZMipCount      = mHiZMipCount;
    cullCb.subchunkCount    = activeHighWater;
    cullCb.enableHiZ        = (mConfig.enableHiZCulling && mHasPrevHiZValid && camera.HasPrevFrame()) ? 1u : 0u;
    cullCb.hiZDepthBias     = mConfig.hizDepthBias;
    cullCb.maxDrawDistSq    = (mConfig.maxDrawDistBlocks > 0.0f)
        ? (mConfig.maxDrawDistBlocks * mConfig.maxDrawDistBlocks)
        : 0.0f;
    cullCb.cullFlags        = 1u;

    const uint64_t cullCbOff = static_cast<uint64_t>(slotIdx) * kCullCbSlotBytes;
    std::memcpy(mMappedCullCb + cullCbOff, &cullCb, sizeof(cullCb));

    // 2. Write descriptor table for Cull pass [0..2] and Terrain pass [3..7]
    const uint32_t heapBaseIdx = slotIdx * kDescriptorsPerSlot;
    auto cpuAt = [&](uint32_t localIdx) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        D3D12_CPU_DESCRIPTOR_HANDLE h = mSrvUavHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(heapBaseIdx + localIdx) * mSrvUavIncSize;
        return h;
    };
    auto gpuAt = [&](uint32_t localIdx) -> D3D12_GPU_DESCRIPTOR_HANDLE {
        D3D12_GPU_DESCRIPTOR_HANDLE h = mSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(heapBaseIdx + localIdx) * mSrvUavIncSize;
        return h;
    };

    // t0 (cull): g_Subchunks
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                     = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement        = 0u;
        d.Buffer.NumElements         = mConfig.maxSubchunkSlots;
        d.Buffer.StructureByteStride = sizeof(SubchunkGpuDesc);
        mDevice->CreateShaderResourceView(mSubchunkDescBuf.Get(), &d, cpuAt(0u));
        // Duplicate at t1 of terrain pass [4]
        mDevice->CreateShaderResourceView(mSubchunkDescBuf.Get(), &d, cpuAt(4u));
    }
    // t1 (cull): g_PrevHiZ
    {
        ID3D12Resource* hizRes = mHiZTex[prevHiZIdx].Get();
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                  = DXGI_FORMAT_R32_FLOAT;
        d.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels     = (hizRes != nullptr) ? mHiZMipCount : 1u;
        mDevice->CreateShaderResourceView(hizRes, &d, cpuAt(1u));
    }
    // u0 (cull): AppendStructuredBuffer<IndirectDrawCmd> with counter in mIndirectCountBuf at offset 0
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format                      = DXGI_FORMAT_UNKNOWN;
        u.ViewDimension               = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.FirstElement         = 0u;
        u.Buffer.NumElements          = mConfig.maxSubchunkSlots;
        u.Buffer.StructureByteStride  = sizeof(uint32_t) + sizeof(D3D12_DRAW_ARGUMENTS);
        u.Buffer.CounterOffsetInBytes = 0u;
        mDevice->CreateUnorderedAccessView(mIndirectArgsBuf.Get(), mIndirectCountBuf.Get(), &u, cpuAt(2u));
    }

    // t0 (terrain): g_QuadArena
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                     = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement        = 0u;
        d.Buffer.NumElements         = mConfig.maxQuads;
        d.Buffer.StructureByteStride = sizeof(TerrainQuad);
        mDevice->CreateShaderResourceView(mQuadArenaBuf.Get(), &d, cpuAt(3u));
    }
    // t2..t3 (terrain): Uncapped active resource-pack 16x16 RGBA8 Albedo & MERS 64-col 2D Tiled Atlases
    // t4 (terrain): Track 1 live latched Mojang 1024x1024 atlas.terrain SRV (with animated flipbooks!)
    const bool hasPackAtlas = (mBlockAlbedoArray != nullptr && mBlockMersArray != nullptr && mBlockAtlasRows > 0u);
    const CapturedAtlasBindings liveAtlas = atlasCapture.Snapshot();
    const bool hasLiveAtlas = liveAtlas.HasAlbedo();
    {
        auto write2DSrv = [&](uint32_t localIdx, ID3D12Resource* res, DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM, UINT mips = 1u) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format                  = (fmt != DXGI_FORMAT_UNKNOWN) ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
            d.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels     = mips;
            mDevice->CreateShaderResourceView(res, &d, cpuAt(localIdx));
        };
        write2DSrv(5u, hasPackAtlas ? mBlockAlbedoArray.Get() : mDummyBlockArray.Get());
        write2DSrv(6u, hasPackAtlas ? mBlockMersArray.Get()   : mDummyBlockArray.Get());
        mBoundLiveAtlas[slotIdx] = hasLiveAtlas ? liveAtlas.albedoResource : nullptr;
        write2DSrv(7u, hasLiveAtlas ? liveAtlas.albedoResource.Get() : mDummyBlockArray.Get(),
                   hasLiveAtlas ? liveAtlas.albedoFormat : DXGI_FORMAT_R8G8B8A8_UNORM,
                   hasLiveAtlas ? UINT_MAX : 1u);
    }

    // 3. Reset AppendStructuredBuffer draw counter to 0 via CopyBufferRegion
    TransitionResource(cmdList, mIndirectCountBuf.Get(), mIndirectCountState, D3D12_RESOURCE_STATE_COPY_DEST);
    mIndirectCountState = D3D12_RESOURCE_STATE_COPY_DEST;
    cmdList->CopyBufferRegion(mIndirectCountBuf.Get(), 0ull, mZeroCounterUpload.Get(), 0ull, 4ull);

    TransitionResource(cmdList, mIndirectCountBuf.Get(), mIndirectCountState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    mIndirectCountState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    TransitionResource(cmdList, mIndirectArgsBuf.Get(), mIndirectArgsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    mIndirectArgsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    if (mHiZTex[prevHiZIdx] != nullptr && mHiZState[prevHiZIdx] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        TransitionResource(cmdList, mHiZTex[prevHiZIdx].Get(), mHiZState[prevHiZIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mHiZState[prevHiZIdx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }

    // 4. Dispatch CSCullChunks
    ID3D12DescriptorHeap* heaps[1] = { mSrvUavHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(mCullRootSig.Get());
    cmdList->SetPipelineState(mCullPso.Get());
    cmdList->SetComputeRootConstantBufferView(0u, mCullCbUpload->GetGPUVirtualAddress() + cullCbOff);
    cmdList->SetComputeRootDescriptorTable(1u, gpuAt(0u));
    cmdList->SetComputeRootDescriptorTable(2u, gpuAt(2u));
    cmdList->Dispatch((activeHighWater + 63u) / 64u, 1u, 1u);

    // 5. Transition indirect args & draw counter -> INDIRECT_ARGUMENT
    D3D12_RESOURCE_BARRIER toInd[2]{};
    toInd[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toInd[0].Transition.pResource   = mIndirectArgsBuf.Get();
    toInd[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toInd[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    toInd[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;

    toInd[1]                        = toInd[0];
    toInd[1].Transition.pResource   = mIndirectCountBuf.Get();
    cmdList->ResourceBarrier(2u, toInd);
    mIndirectArgsState  = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    mIndirectCountState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;

    // 6. Populate TerrainFrameCB
    TerrainFrameCBData frameCb{};
    std::memcpy(frameCb.jitteredViewProj, jitRevZ, sizeof(jitRevZ));
    std::memcpy(frameCb.unjitteredViewProj, unjRevZ, sizeof(unjRevZ));
    std::memcpy(frameCb.prevViewProj, prevRevZ, sizeof(prevRevZ));
    frameCb.cameraPos[0]       = camera.CameraPos()[0];
    frameCb.cameraPos[1]       = camera.CameraPos()[1];
    frameCb.cameraPos[2]       = camera.CameraPos()[2];
    frameCb.cameraPos[3]       = camera.NearPlane();
    frameCb.prevCameraPos[0]   = camera.PrevCameraPos()[0];
    frameCb.prevCameraPos[1]   = camera.PrevCameraPos()[1];
    frameCb.prevCameraPos[2]   = camera.PrevCameraPos()[2];
    frameCb.prevCameraPos[3]   = camera.FarPlane();
    frameCb.renderSize[0]      = targets.width;
    frameCb.renderSize[1]      = targets.height;
    frameCb.hasAlbedoAtlas     = hasPackAtlas ? mBlockAtlasRows : 0u;
    frameCb.hasMersAtlas       = hasPackAtlas ? mBlockAtlasRows : 0u;
    // Pack live atlas (width | height<<16) so PSTerrain avoids per-pixel GetDimensions() at 4K (0 when absent)
    frameCb.hasNormalAtlas     = hasLiveAtlas
        ? ((liveAtlas.albedoWidth & 0xFFFFu) | ((liveAtlas.albedoHeight & 0xFFFFu) << 16u))
        : 0u;
    frameCb.frameIndex         = frameIndex;
    frameCb.normalMapStrength  = 1.0f;
    frameCb.cutoutAlphaRef     = 0.5f;

    const uint64_t frameCbOff = static_cast<uint64_t>(slotIdx) * kFrameCbSlotBytes;
    std::memcpy(mMappedFrameCb + frameCbOff, &frameCb, sizeof(frameCb));

    // 7. Single ExecuteIndirect draw call onto Reverse-Z D32_FLOAT + 5 clean semantic G-buffer MRTs!
    D3D12_VIEWPORT vp{};
    vp.Width    = static_cast<float>(targets.width);
    vp.Height   = static_cast<float>(targets.height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    D3D12_RECT scissor{ 0, 0, static_cast<LONG>(targets.width), static_cast<LONG>(targets.height) };

    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &scissor);
    cmdList->OMSetRenderTargets(5u, targets.rtvHandles, FALSE, &targets.dsvHandle);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->SetGraphicsRootSignature(mTerrainRootSig.Get());
    cmdList->SetPipelineState((opaqueOnly && mTerrainOpaquePso != nullptr) ? mTerrainOpaquePso.Get() : mTerrainPso.Get());
    cmdList->SetGraphicsRootConstantBufferView(0u, mFrameCbUpload->GetGPUVirtualAddress() + frameCbOff);
    cmdList->SetGraphicsRootDescriptorTable(1u, gpuAt(3u));

    cmdList->ExecuteIndirect(
        mCommandSignature.Get(),
        activeHighWater,
        mIndirectArgsBuf.Get(),
        0ull,
        mIndirectCountBuf.Get(),
        0ull
    );
    return true;
}

bool GpuDrivenTerrain::RenderTranslucent(
    ID3D12GraphicsCommandList*        cmdList,
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[2],
    D3D12_CPU_DESCRIPTOR_HANDLE       dsvHandle,
    uint32_t                          width,
    uint32_t                          height,
    uint32_t                          frameSlot
) noexcept {
    if (!mInitialized || cmdList == nullptr || mTerrainTransPso == nullptr ||
        mTerrainRootSig == nullptr || mCommandSignature == nullptr || width == 0u || height == 0u) {
        return false;
    }
    if (mLastActiveHighWater == 0u) {
        return true;
    }
    const uint32_t slotIdx     = frameSlot % kFrameSlots;
    const uint64_t frameCbOff  = static_cast<uint64_t>(slotIdx) * kFrameCbSlotBytes;
    const uint32_t heapBaseIdx = slotIdx * kDescriptorsPerSlot;
    D3D12_GPU_DESCRIPTOR_HANDLE gpuTbl = mSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
    gpuTbl.ptr += static_cast<UINT64>(heapBaseIdx + 3u) * mSrvUavIncSize;

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
    D3D12_RECT scissor{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
    ID3D12DescriptorHeap* heaps[1] = { mSrvUavHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &scissor);
    cmdList->OMSetRenderTargets(2u, rtvHandles, FALSE, &dsvHandle);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->SetGraphicsRootSignature(mTerrainRootSig.Get());
    cmdList->SetPipelineState(mTerrainTransPso.Get());
    cmdList->SetGraphicsRootConstantBufferView(0u, mFrameCbUpload->GetGPUVirtualAddress() + frameCbOff);
    cmdList->SetGraphicsRootDescriptorTable(1u, gpuTbl);
    cmdList->ExecuteIndirect(
        mCommandSignature.Get(),
        mLastActiveHighWater,
        mIndirectArgsBuf.Get(),
        0ull,
        mIndirectCountBuf.Get(),
        0ull
    );
    return true;
}

// ============================================================================
// Conservative Min-Depth Reverse-Z Hi-Z Pyramid Builder
// ============================================================================
bool GpuDrivenTerrain::BuildHiZ(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            customDepthD32f,
    D3D12_RESOURCE_STATES      depthStateBefore,
    D3D12_RESOURCE_STATES      depthStateAfter,
    uint32_t                   depthWidth,
    uint32_t                   depthHeight,
    uint32_t                   frameSlot
) noexcept {
    if (!mInitialized || cmdList == nullptr || customDepthD32f == nullptr || mHiZPso == nullptr ||
        depthWidth == 0u || depthHeight == 0u) {
        return false;
    }
    if (!EnsureHiZResources(depthWidth, depthHeight)) {
        return false;
    }

    const uint32_t slotIdx     = frameSlot % kFrameSlots;
    const uint32_t dstIdx      = mCurrHiZIdx & 1u;
    ID3D12Resource* dstHiZ     = mHiZTex[dstIdx].Get();
    const uint32_t heapBaseIdx = slotIdx * kDescriptorsPerSlot;

    auto cpuAt = [&](uint32_t localIdx) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        D3D12_CPU_DESCRIPTOR_HANDLE h = mSrvUavHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(heapBaseIdx + localIdx) * mSrvUavIncSize;
        return h;
    };
    auto gpuAt = [&](uint32_t localIdx) -> D3D12_GPU_DESCRIPTOR_HANDLE {
        D3D12_GPU_DESCRIPTOR_HANDLE h = mSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(heapBaseIdx + localIdx) * mSrvUavIncSize;
        return h;
    };

    TransitionResource(cmdList, customDepthD32f, depthStateBefore, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    TransitionResource(cmdList, dstHiZ, mHiZState[dstIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    mHiZState[dstIdx] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    ID3D12DescriptorHeap* heaps[1] = { mSrvUavHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(mHiZRootSig.Get());
    cmdList->SetPipelineState(mHiZPso.Get());

    const DXGI_FORMAT srcDepthSrvFmt = ResolveDepthSrvFormat(customDepthD32f->GetDesc().Format);
    uint32_t srcW = depthWidth;
    uint32_t srcH = depthHeight;

    for (uint32_t mip = 0u; mip < mHiZMipCount; ++mip) {
        const uint32_t dstW = (std::max)(mHiZWidth >> mip, 1u);
        const uint32_t dstH = (std::max)(mHiZHeight >> mip, 1u);
        const uint32_t pairBase = 9u + mip * 2u;

        // Source SRV
        if (mip == 0u) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format                  = srcDepthSrvFmt;
            sd.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels     = 1u;
            mDevice->CreateShaderResourceView(customDepthD32f, &sd, cpuAt(pairBase));
        } else {
            // Transition previous mip UAV -> NON_PIXEL_SHADER_RESOURCE for reading
            TransitionResource(cmdList, dstHiZ,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                               mip - 1u);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format                    = DXGI_FORMAT_R32_FLOAT;
            sd.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping   = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MostDetailedMip = mip - 1u;
            sd.Texture2D.MipLevels       = 1u;
            mDevice->CreateShaderResourceView(dstHiZ, &sd, cpuAt(pairBase));
        }

        // Destination UAV for current mip
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format             = DXGI_FORMAT_R32_FLOAT;
            ud.ViewDimension      = D3D12_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = mip;
            mDevice->CreateUnorderedAccessView(dstHiZ, nullptr, &ud, cpuAt(pairBase + 1u));
        }

        HiZBuildCBData cb{};
        cb.srcDims[0] = srcW;
        cb.srcDims[1] = srcH;
        cb.dstDims[0] = dstW;
        cb.dstDims[1] = dstH;
        cb.srcMip     = 0u; // SRV view is already bound with MostDetailedMip = mip - 1
        cb.isCopyPass = (mip == 0u) ? 1u : 0u;

        cmdList->SetComputeRoot32BitConstants(0u, 8u, &cb, 0u);
        cmdList->SetComputeRootDescriptorTable(1u, gpuAt(pairBase));
        cmdList->SetComputeRootDescriptorTable(2u, gpuAt(pairBase + 1u));
        cmdList->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);

        srcW = dstW;
        srcH = dstH;
    }

    // Transition last mip UAV -> NON_PIXEL_SHADER_RESOURCE so entire texture is uniformly in SRV state
    TransitionResource(cmdList, dstHiZ,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       mHiZMipCount - 1u);
    mHiZState[dstIdx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    TransitionResource(cmdList, customDepthD32f, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthStateAfter);

    // Flip ping-pong so next frame's CSCullChunks reads the freshly built Hi-Z pyramid
    mCurrHiZIdx ^= 1u;
    mHasPrevHiZValid = true;
    return true;
}

// ============================================================================
// ~0.05 ms Fullscreen Reverse-Z D32_FLOAT -> Mojang D24_UNORM_S8_UINT Depth Blit
// ============================================================================
bool GpuDrivenTerrain::BlitReverseZToD24S8(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcReverseZDepth,
    D3D12_RESOURCE_STATES      srcDepthStateBefore,
    D3D12_RESOURCE_STATES      srcDepthStateAfter,
    uint32_t                   srcWidth,
    uint32_t                   srcHeight,
    ID3D12Resource*            dstMojangD24S8,
    D3D12_RESOURCE_STATES      dstDepthStateBefore,
    D3D12_RESOURCE_STATES      dstDepthStateAfter,
    uint32_t                   dstWidth,
    uint32_t                   dstHeight,
    float                      srcNear,
    float                      srcFar,
    float                      dstNear,
    float                      dstFar,
    bool                       dstIsReverseZ,
    uint32_t                   frameSlot,
    bool                       discardSky,
    float                      depthBias
) noexcept {
    if (!mInitialized || cmdList == nullptr || srcReverseZDepth == nullptr || dstMojangD24S8 == nullptr ||
        mDepthBlitPso == nullptr || srcWidth == 0u || srcHeight == 0u || dstWidth == 0u || dstHeight == 0u) {
        return false;
    }

    const uint32_t slotIdx     = frameSlot % kFrameSlots;
    const uint32_t heapBaseIdx = slotIdx * kDescriptorsPerSlot;

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = mSrvUavHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(heapBaseIdx + 8u) * mSrvUavIncSize;
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = mSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(heapBaseIdx + 8u) * mSrvUavIncSize;

    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                  = ResolveDepthSrvFormat(srcReverseZDepth->GetDesc().Format);
        sd.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels     = 1u;
        mDevice->CreateShaderResourceView(srcReverseZDepth, &sd, srvCpu);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu = mBlitDsvHeap->GetCPUDescriptorHandleForHeapStart();
    dsvCpu.ptr += static_cast<SIZE_T>(slotIdx) * mDsvIncSize;
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        mDevice->CreateDepthStencilView(dstMojangD24S8, &dd, dsvCpu);
    }

    TransitionResource(cmdList, srcReverseZDepth, srcDepthStateBefore, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    TransitionResource(cmdList, dstMojangD24S8, dstDepthStateBefore, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    DepthBlitCBData cb{};
    cb.srcNear   = srcNear;
    cb.srcFar    = srcFar;
    cb.dstNear   = dstNear;
    cb.dstFar    = dstFar;
    cb.flags     = (dstIsReverseZ ? 1u : 0u) | (discardSky ? 2u : 0u);
    cb.srcWidth  = srcWidth;
    cb.srcHeight = srcHeight;
    cb.depthBias = depthBias;

    D3D12_VIEWPORT vp{};
    vp.Width    = static_cast<float>(dstWidth);
    vp.Height   = static_cast<float>(dstHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    D3D12_RECT scissor{ 0, 0, static_cast<LONG>(dstWidth), static_cast<LONG>(dstHeight) };

    ID3D12DescriptorHeap* heaps[1] = { mSrvUavHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &scissor);
    cmdList->OMSetRenderTargets(0u, nullptr, FALSE, &dsvCpu);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->SetGraphicsRootSignature(mDepthBlitRootSig.Get());
    cmdList->SetPipelineState(mDepthBlitPso.Get());
    cmdList->SetGraphicsRoot32BitConstants(0u, 8u, &cb, 0u);
    cmdList->SetGraphicsRootDescriptorTable(1u, srvGpu);
    cmdList->DrawInstanced(3u, 1u, 0u, 0u);

    TransitionResource(cmdList, srcReverseZDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, srcDepthStateAfter);
    TransitionResource(cmdList, dstMojangD24S8, D3D12_RESOURCE_STATE_DEPTH_WRITE, dstDepthStateAfter);
    return true;
}

bool GpuDrivenTerrain::HasCustomFallback(const dxr::SubchunkKey& key) const noexcept {
    std::lock_guard<std::mutex> lk(mAllocMutex);
    return mCustomFallbackSet.find(key) != mCustomFallbackSet.end();
}

TerrainGpuStats GpuDrivenTerrain::Stats() const noexcept {
    std::lock_guard<std::mutex> lk(mAllocMutex);
    TerrainGpuStats s{};
    s.activeSubchunks      = static_cast<uint32_t>(mSubchunkMap.size());
    s.slotHighWater        = mSlotHighWater;
    s.usedQuads            = mQuadAllocator.UsedQuads();
    s.capacityQuads        = mQuadAllocator.CapacityQuads();
    s.pendingUploads       = static_cast<uint32_t>(mPendingUploads.size());
    s.retiredRanges        = static_cast<uint32_t>(mRetiredQuads.size());
    s.customFallbackChunks = static_cast<uint32_t>(mCustomFallbackSet.size());
    s.hizReady             = mHasPrevHiZValid;
    return s;
}

} // namespace vibrantpt::terrain
