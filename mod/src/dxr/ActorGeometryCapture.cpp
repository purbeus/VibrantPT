#include "dxr/ActorGeometryCapture.h"
#include "dxr/DxilReflector.h"
#include "core/AsyncLogger.h"
#include "core/SettingsStore.h"
#include "dxr/ActorSkinDXIL.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vibrantpt::dxr {

namespace {

struct ActorSkinConstants {
    uint32_t triCount;
    uint32_t startIndex;
    int32_t  baseVertex;
    uint32_t startInstance;
    uint32_t indexCountPerInst;
    uint32_t isIndexed;
    uint32_t is16BitIndex;
    uint32_t isInstanced;
    uint32_t vbStride;
    uint32_t vbSizeBytes;
    uint32_t posOffset;
    uint32_t posFmt;
    uint32_t boneOffset;
    uint32_t boneFmt;
    uint32_t hasBone;
    uint32_t ibSizeBytes;
    uint32_t instStride;
    uint32_t instSizeBytes;
    uint32_t instOff0;
    uint32_t instOff1;
    uint32_t instOff2;
    uint32_t outTriOffset;
    uint32_t coordMode;
    uint32_t bonesRegOff;
    float    camDeltaX;
    float    camDeltaY;
    float    camDeltaZ;
    uint32_t modelRegOff;
    uint32_t normOffset;
    uint32_t normFmt;
    uint32_t uvOffset;
    uint32_t uvFmt;
    uint32_t colorOffset;
    uint32_t colorFmt;
    uint32_t attrFlags;
    uint32_t uvAnimRegOff;
    uint32_t gbufTriOffset;
    uint32_t packedPbr;
};
static_assert(sizeof(ActorSkinConstants) == 38u * 4u, "ActorSkinConstants must be 38 DWORDs");

uint32_t DxgiFormatByteSize(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT: return 16u;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:    return 12u;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:       return 8u;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:     return 4u;
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R16_FLOAT:         return 2u;
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:           return 1u;
    default:                            return 4u;
    }
}

bool CreateDefaultBuffer(
    ID3D12Device*                           device,
    uint64_t                                sizeBytes,
    D3D12_RESOURCE_FLAGS                    flags,
    D3D12_RESOURCE_STATES                   initState,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes
) noexcept {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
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
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr, IID_PPV_ARGS(outRes.ReleaseAndGetAddressOf())
    ));
}

} // namespace

ActorGeometryCapture& ActorGeometryCapture::Instance() noexcept {
    static ActorGeometryCapture* sInstance = new ActorGeometryCapture();
    return *sInstance;
}

bool ActorGeometryCapture::Initialize(ID3D12Device* device) noexcept {
    if (mInitialized) return true;
    if (device == nullptr) return false;

    Microsoft::WRL::ComPtr<ID3D12Device5> dev5;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dev5)))) {
        return false;
    }
    mDevice = device;

    // 7-param root signature: 38 DWORD root constants + 1 Root CBV + 3 Root SRVs + 2 Root UAVs (50 DWORDs <= 64)
    D3D12_ROOT_PARAMETER params[7]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.RegisterSpace  = 0u;
    params[0].Constants.Num32BitValues = 38u;
    params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1u;
    params[1].Descriptor.RegisterSpace  = 0u;
    params[1].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    for (UINT i = 0u; i < 3u; ++i) {
        params[2u + i].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2u + i].Descriptor.ShaderRegister = i;
        params[2u + i].Descriptor.RegisterSpace  = 0u;
        params[2u + i].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
    }

    params[5].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[5].Descriptor.ShaderRegister = 0u;
    params[5].Descriptor.RegisterSpace  = 0u;
    params[5].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[6].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[6].Descriptor.ShaderRegister = 1u;
    params[6].Descriptor.RegisterSpace  = 0u;
    params[6].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 7u;
    rsDesc.pParameters   = params;
    rsDesc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))) {
        return false;
    }
    if (FAILED(device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&mRootSig)))) {
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = mRootSig.Get();
    psoDesc.CS             = { kActorSkinDXIL, sizeof(kActorSkinDXIL) };
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&mPso)))) {
        return false;
    }

    const uint64_t vertBytes = static_cast<uint64_t>(kMaxActorTris) * 36ull;
    if (!CreateDefaultBuffer(device, vertBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mSkinnedVertBuffer)) {
        return false;
    }
    const uint64_t gbufVertBytes = static_cast<uint64_t>(kMaxGbufActorTris) * 3ull * 64ull;
    if (!CreateDefaultBuffer(device, gbufVertBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mSkinnedGbufVertBuffer)) {
        return false;
    }
    if (!CreateDefaultBuffer(device, 256ull, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mDummySrvBuffer)) {
        return false;
    }

    D3D12_RAYTRACING_GEOMETRY_DESC gDesc{};
    gDesc.Type                                 = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    gDesc.Flags                                = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    gDesc.Triangles.VertexFormat               = DXGI_FORMAT_R32G32B32_FLOAT;
    gDesc.Triangles.VertexCount                = kMaxActorTris * 3u;
    gDesc.Triangles.VertexBuffer.StartAddress  = mSkinnedVertBuffer->GetGPUVirtualAddress();
    gDesc.Triangles.VertexBuffer.StrideInBytes = 12u;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type           = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags          = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    inputs.NumDescs       = 1u;
    inputs.DescsLayout    = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = &gDesc;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    if (prebuild.ResultDataMaxSizeInBytes == 0ull || prebuild.ScratchDataSizeInBytes == 0ull) {
        return false;
    }

    mBlasScratchBytes = prebuild.ScratchDataSizeInBytes;
    if (!CreateDefaultBuffer(device, mBlasScratchBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, mActorBlasScratch)) {
        return false;
    }
    for (uint32_t i = 0u; i < kBlasSlots; ++i) {
        if (!CreateDefaultBuffer(device, prebuild.ResultDataMaxSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, mActorBlasBuffer[i])) {
            return false;
        }
    }

    mInitialized = true;
    return true;
}

void ActorGeometryCapture::Shutdown() noexcept {
    mInitialized = false;
    mLastGbufBatches.clear();
    for (auto& b : mActorBlasBuffer) b.Reset();
    mActorBlasScratch.Reset();
    mDummySrvBuffer.Reset();
    mSkinnedGbufVertBuffer.Reset();
    mSkinnedVertBuffer.Reset();
    mPso.Reset();
    mRootSig.Reset();
    mDevice.Reset();
    {
        std::unique_lock<std::shared_mutex> lk(mPsoMutex);
        mPsoLayouts.clear();
        mPsoLayoutVersion.fetch_add(1ull, std::memory_order_release);
    }
    {
        std::unique_lock<std::shared_mutex> lk(mRootSigMutex);
        mRootSigMaps.clear();
        mRootSigVersion.fetch_add(1ull, std::memory_order_release);
    }
    ClearCbvDescriptorMap();
    ResetFrameCaptures();
}

void ActorGeometryCapture::RegisterRootSignature(ID3D12RootSignature* rootSig, const void* blob, size_t blobLen) noexcept {
    if (rootSig == nullptr || blob == nullptr || blobLen < 16u) return;

    Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> deser;
    if (FAILED(::D3D12CreateVersionedRootSignatureDeserializer(blob, blobLen, IID_PPV_ARGS(&deser))) || !deser) {
        return;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc = deser->GetUnconvertedRootSignatureDesc();
    if (vdesc == nullptr) return;

    RootSigBindingMap map{};
    auto recordRange = [&](uint8_t paramIdx, D3D12_DESCRIPTOR_RANGE_TYPE rtype, UINT baseReg, UINT regSpace, UINT numDesc, UINT offsetInTable, UINT& runningOff) noexcept {
        const UINT effOff = (offsetInTable == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) ? runningOff : offsetInTable;
        if (regSpace == 0u) {
            auto checkReg = [&](UINT targetReg, RootSlotLoc& dst) noexcept {
                if (dst.paramIdx != 0xFFu) return;
                if (targetReg >= baseReg && (numDesc == UINT_MAX || (targetReg - baseReg) < numDesc)) {
                    const UINT slot = effOff + (targetReg - baseReg);
                    if (slot <= 0xFFFFu) {
                        dst.paramIdx = paramIdx;
                        dst.isTable  = 1u;
                        dst.tableOff = static_cast<uint16_t>(slot);
                    }
                }
            };
            if (rtype == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                checkReg(0u, map.cb0);
                checkReg(1u, map.cb1);
            } else if (rtype == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
                checkReg(0u, map.t0);
                checkReg(1u, map.t1);
                checkReg(2u, map.t2);
            }
        }
        if (numDesc != UINT_MAX && effOff <= 0xFFFFu) {
            runningOff = effOff + numDesc;
        }
    };

    if (vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
        const auto& d = vdesc->Desc_1_0;
        for (UINT pi = 0u; pi < d.NumParameters && pi < 64u && d.pParameters != nullptr; ++pi) {
            const auto& p = d.pParameters[pi];
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p.Descriptor.RegisterSpace == 0u) {
                if (p.Descriptor.ShaderRegister == 0u && map.cb0.paramIdx == 0xFFu) {
                    map.cb0 = { static_cast<uint8_t>(pi), 0u, 0u };
                } else if (p.Descriptor.ShaderRegister == 1u && map.cb1.paramIdx == 0xFFu) {
                    map.cb1 = { static_cast<uint8_t>(pi), 0u, 0u };
                }
            } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && p.DescriptorTable.pDescriptorRanges != nullptr) {
                UINT runningOff = 0u;
                for (UINT ri = 0u; ri < p.DescriptorTable.NumDescriptorRanges; ++ri) {
                    const auto& r = p.DescriptorTable.pDescriptorRanges[ri];
                    recordRange(static_cast<uint8_t>(pi), r.RangeType, r.BaseShaderRegister, r.RegisterSpace,
                                r.NumDescriptors, r.OffsetInDescriptorsFromTableStart, runningOff);
                }
            }
        }
    } else if (vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
        const auto& d = vdesc->Desc_1_1;
        for (UINT pi = 0u; pi < d.NumParameters && pi < 64u && d.pParameters != nullptr; ++pi) {
            const auto& p = d.pParameters[pi];
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p.Descriptor.RegisterSpace == 0u) {
                if (p.Descriptor.ShaderRegister == 0u && map.cb0.paramIdx == 0xFFu) {
                    map.cb0 = { static_cast<uint8_t>(pi), 0u, 0u };
                } else if (p.Descriptor.ShaderRegister == 1u && map.cb1.paramIdx == 0xFFu) {
                    map.cb1 = { static_cast<uint8_t>(pi), 0u, 0u };
                }
            } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && p.DescriptorTable.pDescriptorRanges != nullptr) {
                UINT runningOff = 0u;
                for (UINT ri = 0u; ri < p.DescriptorTable.NumDescriptorRanges; ++ri) {
                    const auto& r = p.DescriptorTable.pDescriptorRanges[ri];
                    recordRange(static_cast<uint8_t>(pi), r.RangeType, r.BaseShaderRegister, r.RegisterSpace,
                                r.NumDescriptors, r.OffsetInDescriptorsFromTableStart, runningOff);
                }
            }
        }
    }

    map.valid = (map.cb0.paramIdx != 0xFFu || map.cb1.paramIdx != 0xFFu || map.t0.paramIdx != 0xFFu);
    if (map.valid) {
        std::unique_lock<std::shared_mutex> lk(mRootSigMutex);
        mRootSigMaps[rootSig] = map;
        mRootSigVersion.fetch_add(1ull, std::memory_order_release);
    }
}

bool ActorGeometryCapture::LookupRootSignatureBindings(ID3D12RootSignature* rootSig, RootSigBindingMap& outMap) const noexcept {
    if (rootSig == nullptr) return false;
    struct RsCacheEnt { ID3D12RootSignature* k; RootSigBindingMap v; bool hit; };
    static thread_local uint64_t   tl_RsVer = 0ull;
    static thread_local RsCacheEnt tl_RsCache[8]{};
    static thread_local uint32_t   tl_RsCur = 0u;
    const uint64_t curVer = mRootSigVersion.load(std::memory_order_acquire);
    if (tl_RsVer != curVer) {
        for (auto& e : tl_RsCache) { e.k = nullptr; e.hit = false; }
        tl_RsVer = curVer;
        tl_RsCur = 0u;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (tl_RsCache[i].k == rootSig) {
            if (tl_RsCache[i].hit) outMap = tl_RsCache[i].v;
            return tl_RsCache[i].hit;
        }
    }
    RootSigBindingMap found{};
    bool ok = false;
    {
        std::shared_lock<std::shared_mutex> lk(mRootSigMutex);
        auto it = mRootSigMaps.find(rootSig);
        if (it != mRootSigMaps.end() && it->second.valid) {
            found = it->second;
            ok    = true;
        }
    }
    tl_RsCache[tl_RsCur & 7u] = { rootSig, found, ok };
    ++tl_RsCur;
    if (ok) outMap = found;
    return ok;
}

void ActorGeometryCapture::RegisterActorPso(
    ID3D12PipelineState*           pso,
    const D3D12_INPUT_LAYOUT_DESC& inputLayout,
    const D3D12_SHADER_BYTECODE&   vsBytecode,
    const D3D12_SHADER_BYTECODE&   psBytecode,
    bool                           blendEnable,
    uint32_t                       defaultModelRegBase,
    uint32_t                       defaultBonesRegBase,
    bool                           allowUnifiedGbuf,
    uint8_t                        actorMatKind
) noexcept {
    if (pso == nullptr || inputLayout.pInputElementDescs == nullptr || inputLayout.NumElements == 0u) return;

    ActorPsoLayout layout{};
    layout.modelRegBase     = defaultModelRegBase;
    layout.bonesRegBase     = defaultBonesRegBase;
    layout.isEntityMat      = (defaultModelRegBase == 2u) || (actorMatKind == 1u);
    layout.allowUnifiedGbuf = allowUnifiedGbuf && !blendEnable; // Alpha-blended transparent actors render natively via simple_entity_relight
    layout.actorMatKind     = actorMatKind;
    layout.uvAnimRegOff     = (defaultModelRegBase == 10u) ? 61u : ((defaultModelRegBase == 2u) ? 55u : 0xFFFFFFFFu);

    // 1. Exact DXIL VS reflection (STAT + DXIL chunks -> exact u_model, Bones, UVAnimation, UVScale, PrevWorld)
    DxilShaderReflection vsRefl{};
    if (vsBytecode.pShaderBytecode != nullptr && vsBytecode.BytecodeLength >= 36u &&
        ReflectDxilShader(vsBytecode.pShaderBytecode, vsBytecode.BytecodeLength, vsRefl) && vsRefl.valid) {
        if (vsRefl.vsModelReg != DxilShaderReflection::kNoReg) layout.modelRegBase = vsRefl.vsModelReg;
        if (vsRefl.vsBonesReg != DxilShaderReflection::kNoReg) layout.bonesRegBase = vsRefl.vsBonesReg;
        else if (vsRefl.vsHasPrevWorld) layout.bonesRegBase = 28u;
        if (vsRefl.vsUvAnimReg != DxilShaderReflection::kNoReg) {
            // Entity.material.bin glint VS repurposes UVAnimation for glint angles while keeping TEXCOORD0 raw
            layout.uvAnimRegOff = (layout.isEntityMat && vsRefl.vsHasUvScale) ? 0xFFFFFFFFu : static_cast<uint32_t>(vsRefl.vsUvAnimReg);
        } else {
            layout.uvAnimRegOff = 0xFFFFFFFFu;
        }
    }

    // 2. Exact DXIL PS reflection (STAT + DXIL chunks -> exact hasDiscard, srvMask, and every FragmentUniforms reg)
    DxilShaderReflection psRefl{};
    if (psBytecode.pShaderBytecode != nullptr && psBytecode.BytecodeLength >= 36u &&
        ReflectDxilShader(psBytecode.pShaderBytecode, psBytecode.BytecodeLength, psRefl) && psRefl.valid) {
        layout.psReflected      = true;
        layout.psHasDiscard     = psRefl.hasDiscard;
        layout.psSrvMask        = psRefl.srvMask;
        layout.psOverlayReg     = psRefl.psOverlayReg;
        layout.psColorBasedReg  = psRefl.psColorBasedReg;
        layout.psMatColorReg    = psRefl.psMatColorReg;
        layout.psChangeColorReg = psRefl.psChangeColorReg;
        layout.psTintColorReg   = psRefl.psTintColorReg;
        layout.psGlintColorReg  = psRefl.psGlintColorReg;
        layout.psTintedAlphaReg = psRefl.psTintedAlphaReg;
        if (psRefl.psDiscardValReg != DxilShaderReflection::kNoReg) {
            layout.psFpEpsOrDiscReg = psRefl.psDiscardValReg;
            layout.psUseDiscardVal  = true;
        } else {
            layout.psFpEpsOrDiscReg = psRefl.psFpEpsilonReg;
            layout.psUseDiscardVal  = false;
        }
        // Only single-tex (t0) and 2-tex (t0+t1) opaque/alpha-test PS enter unified G-buffer.
        // Depth-only (srvMask==0), t1-only-without-t0, and 3-tex (t2) shaders fall through cleanly.
        if ((psRefl.srvMask & 0x01u) == 0u || (psRefl.srvMask & 0x04u) != 0u) {
            layout.allowUnifiedGbuf = false;
        }
    } else if (layout.isEntityMat) {
        // Legacy SHEX fallback: Entity always puts OverlayColor@0 and never reads COLOR0
        layout.psOverlayReg = 0u;
    }

    bool isg1Found    = false;
    bool isg1UsesBone = false;
    if (vsBytecode.pShaderBytecode != nullptr && vsBytecode.BytecodeLength >= 36u) {
        const auto*  bytes = static_cast<const uint8_t*>(vsBytecode.pShaderBytecode);
        const size_t len   = vsBytecode.BytecodeLength;
        bool         resolvedFromRdef = vsRefl.valid;
        if (bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'B' && bytes[3] == 'C') {
            uint32_t chunkCount = 0u;
            std::memcpy(&chunkCount, bytes + 28u, 4u);
            if (chunkCount <= 64u && 32u + static_cast<size_t>(chunkCount) * 4u <= len) {
                for (uint32_t ci = 0u; ci < chunkCount; ++ci) {
                    uint32_t cOff = 0u;
                    std::memcpy(&cOff, bytes + 32u + static_cast<size_t>(ci) * 4u, 4u);
                    if (static_cast<size_t>(cOff) + 8u > len) continue;
                    uint32_t cSize = 0u;
                    std::memcpy(&cSize, bytes + cOff + 4u, 4u);
                    const size_t pOff = static_cast<size_t>(cOff) + 8u;
                    if (pOff + cSize > len) continue;
                    const uint8_t* pay = bytes + pOff;
                    if (std::memcmp(bytes + cOff, "ISG1", 4u) == 0 && cSize >= 8u) {
                        uint32_t elemCount = 0u;
                        std::memcpy(&elemCount, pay, 4u);
                        if (elemCount <= 32u && 8u + static_cast<size_t>(elemCount) * 32u <= cSize) {
                            isg1Found = true;
                            for (uint32_t ei = 0u; ei < elemCount; ++ei) {
                                const size_t eOff = 8u + static_cast<size_t>(ei) * 32u;
                                uint32_t nameOff = 0u, semIdx = 0u;
                                std::memcpy(&nameOff, pay + eOff + 4u, 4u);
                                std::memcpy(&semIdx,  pay + eOff + 8u, 4u);
                                const uint8_t rwMask = pay[eOff + 25u];
                                if (semIdx == 0u && nameOff < cSize && (cSize - nameOff) >= 13u &&
                                    std::memcmp(pay + nameOff, "BLENDINDICES", 13u) == 0) {
                                    if (rwMask != 0u) isg1UsesBone = true;
                                }
                            }
                        }
                    } else if (!resolvedFromRdef && std::memcmp(bytes + cOff, "RDEF", 4u) == 0 && cSize >= 28u) {
                        uint32_t cbCount = 0u, cbOff = 0u;
                        std::memcpy(&cbCount, pay + 0u, 4u);
                        std::memcpy(&cbOff,   pay + 4u, 4u);
                        const uint8_t verMajor = pay[17];
                        const uint32_t varStride = (verMajor >= 5u) ? 40u : 24u;
                        for (uint32_t bi = 0u; bi < cbCount && bi < 32u && !resolvedFromRdef; ++bi) {
                            const size_t bPos = static_cast<size_t>(cbOff) + static_cast<size_t>(bi) * 24u;
                            if (bPos + 24u > cSize) break;
                            uint32_t vCount = 0u, vOff = 0u;
                            std::memcpy(&vCount, pay + bPos + 8u,  4u);
                            std::memcpy(&vOff,   pay + bPos + 12u, 4u);
                            for (uint32_t vi = 0u; vi < vCount && vi < 128u; ++vi) {
                                const size_t vPos = static_cast<size_t>(vOff) + static_cast<size_t>(vi) * varStride;
                                if (vPos + 8u > cSize) break;
                                uint32_t nameOff = 0u, startByte = 0u;
                                std::memcpy(&nameOff,   pay + vPos + 0u, 4u);
                                std::memcpy(&startByte, pay + vPos + 4u, 4u);
                                if (nameOff < cSize && (cSize - nameOff) >= 6u &&
                                    std::memcmp(pay + nameOff, "Bones", 6u) == 0 && (startByte % 16u) == 0u) {
                                    layout.bonesRegBase = startByte / 16u;
                                    resolvedFromRdef = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    uint32_t slotRunningOff[16]{};
    bool hasPos = false;
    bool hasT5 = false, hasT6 = false, hasT7 = false;

    for (UINT i = 0u; i < inputLayout.NumElements; ++i) {
        const auto& el = inputLayout.pInputElementDescs[i];
        if (el.SemanticName == nullptr || el.InputSlot >= 16u) continue;
        const uint32_t byteOff = (el.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT)
            ? slotRunningOff[el.InputSlot]
            : el.AlignedByteOffset;
        slotRunningOff[el.InputSlot] = byteOff + DxgiFormatByteSize(el.Format);

        if (_stricmp(el.SemanticName, "POSITION") == 0 && el.SemanticIndex == 0u) {
            layout.posSlot   = el.InputSlot;
            layout.posOffset = byteOff;
            if (el.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) layout.posFmt = 1u;
            else if (el.Format == DXGI_FORMAT_R16G16B16A16_SNORM) layout.posFmt = 2u;
            else layout.posFmt = 0u;
            hasPos = true;
        } else if (_stricmp(el.SemanticName, "NORMAL") == 0 && el.SemanticIndex == 0u) {
            layout.normSlot   = el.InputSlot;
            layout.normOffset = byteOff;
            if (el.Format == DXGI_FORMAT_R32G32B32_FLOAT || el.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) layout.normFmt = 1u;
            else if (el.Format == DXGI_FORMAT_R16G16B16A16_SNORM) layout.normFmt = 2u;
            else if (el.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) layout.normFmt = 3u;
            else if (el.Format == DXGI_FORMAT_R8G8B8A8_UNORM) layout.normFmt = 4u;
            else if (el.Format == DXGI_FORMAT_R10G10B10A2_UNORM) layout.normFmt = 5u;
            else layout.normFmt = 0u;
            layout.hasNorm = true;
        } else if (_stricmp(el.SemanticName, "COLOR") == 0 && el.SemanticIndex == 0u) {
            layout.colorSlot   = el.InputSlot;
            layout.colorOffset = byteOff;
            if (el.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) layout.colorFmt = 1u;
            else if (el.Format == DXGI_FORMAT_R16G16B16A16_UNORM) layout.colorFmt = 2u;
            else layout.colorFmt = 0u;
            layout.hasColor = true;
        } else if (_stricmp(el.SemanticName, "BLENDINDICES") == 0 && el.SemanticIndex == 0u) {
            layout.boneSlot   = el.InputSlot;
            layout.boneOffset = byteOff;
            if (el.Format == DXGI_FORMAT_R16_SINT || el.Format == DXGI_FORMAT_R16_UINT || el.Format == DXGI_FORMAT_R16G16B16A16_UINT) layout.boneFmt = 1u;
            else if (el.Format == DXGI_FORMAT_R8G8B8A8_UINT || el.Format == DXGI_FORMAT_R8_UINT) layout.boneFmt = 2u;
            else if (el.Format == DXGI_FORMAT_R32_FLOAT) layout.boneFmt = 3u;
            else layout.boneFmt = 0u;
            layout.hasBone = true;
        } else if (_stricmp(el.SemanticName, "TEXCOORD") == 0) {
            if (el.SemanticIndex == 0u) {
                layout.uvSlot   = el.InputSlot;
                layout.uvOffset = byteOff;
                if (el.Format == DXGI_FORMAT_R16G16_UNORM) layout.uvFmt = 1u;
                else if (el.Format == DXGI_FORMAT_R16G16_FLOAT) layout.uvFmt = 2u;
                else layout.uvFmt = 0u;
                layout.hasUv = true;
            }
            else if (el.SemanticIndex == 7u) { layout.instSlot = el.InputSlot; layout.instOff0 = byteOff; hasT7 = true; }
            else if (el.SemanticIndex == 6u) { layout.instSlot = el.InputSlot; layout.instOff1 = byteOff; hasT6 = true; }
            else if (el.SemanticIndex == 5u) { layout.instSlot = el.InputSlot; layout.instOff2 = byteOff; hasT5 = true; }
        }
    }

    if (isg1Found && !isg1UsesBone) {
        layout.hasBone = false; // Pure-instanced VS variant does not read BLENDINDICES or Bones[]
    }
    layout.isInstanced = (hasT5 && hasT6 && hasT7);
    layout.valid = hasPos;
    if (layout.valid) {
        std::unique_lock<std::shared_mutex> lk(mPsoMutex);
        mPsoLayouts[pso] = layout;
        mPsoLayoutVersion.fetch_add(1ull, std::memory_order_release);
    }
}

bool ActorGeometryCapture::LookupActorPsoLayout(ID3D12PipelineState* pso, ActorPsoLayout& outLayout) const noexcept {
    if (pso == nullptr) return false;
    struct ActPsoEnt { ID3D12PipelineState* k; ActorPsoLayout v; bool hitValid; };
    static thread_local uint64_t  tl_ActPsoVer = 0ull;
    static thread_local ActPsoEnt tl_ActCache[8]{};
    static thread_local uint32_t  tl_ActCur = 0u;
    const uint64_t curVer = mPsoLayoutVersion.load(std::memory_order_acquire);
    if (tl_ActPsoVer != curVer) { for (auto& e : tl_ActCache) { e.k = nullptr; e.hitValid = false; } tl_ActPsoVer = curVer; tl_ActCur = 0u; }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (tl_ActCache[i].k == pso) { if (tl_ActCache[i].hitValid) outLayout = tl_ActCache[i].v; return tl_ActCache[i].hitValid; }
    }
    ActorPsoLayout found{};
    bool ok = false;
    {
        std::shared_lock<std::shared_mutex> lk(mPsoMutex);
        auto it = mPsoLayouts.find(pso);
        if (it != mPsoLayouts.end() && it->second.valid) { found = it->second; ok = true; }
    }
    tl_ActCache[tl_ActCur & 7u] = { pso, found, ok };
    ++tl_ActCur;
    if (ok) outLayout = found;
    return ok;
}

void ActorGeometryCapture::RecordCbvDescriptor(SIZE_T cpuDescPtr, D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
    if (cpuDescPtr == 0u) return;
    std::unique_lock<std::shared_mutex> lk(mCbvMutex);
    if (mCpuCbvMap.size() > 65536u) mCpuCbvMap.clear();
    mCpuCbvMap[cpuDescPtr] = gpuVa;
}

void ActorGeometryCapture::CopyCbvDescriptors(SIZE_T dstStart, SIZE_T srcStart, uint32_t count, uint32_t incSize) noexcept {
    if (dstStart == 0u || srcStart == 0u || count == 0u || incSize == 0u) return;
    std::unique_lock<std::shared_mutex> lk(mCbvMutex);
    for (uint32_t i = 0u; i < count; ++i) {
        auto it = mCpuCbvMap.find(srcStart + static_cast<SIZE_T>(i) * incSize);
        if (it != mCpuCbvMap.end()) {
            mCpuCbvMap[dstStart + static_cast<SIZE_T>(i) * incSize] = it->second;
        }
    }
}

D3D12_GPU_VIRTUAL_ADDRESS ActorGeometryCapture::LookupCbvDescriptor(SIZE_T cpuDescPtr) const noexcept {
    if (cpuDescPtr == 0u) return 0ull;
    std::shared_lock<std::shared_mutex> lk(mCbvMutex);
    auto it = mCpuCbvMap.find(cpuDescPtr);
    return (it != mCpuCbvMap.end()) ? it->second : 0ull;
}

void ActorGeometryCapture::ClearCbvDescriptorMap() noexcept {
    std::unique_lock<std::shared_mutex> lk(mCbvMutex);
    mCpuCbvMap.clear();
}

void ActorGeometryCapture::OnCmdListReset(ID3D12GraphicsCommandList* cmdList) noexcept {
    if (cmdList == nullptr) return;
    std::lock_guard<std::mutex> lk(mDrawsMutex);
    auto it = mCmdListDraws.find(cmdList);
    if (it != mCmdListDraws.end()) {
        it->second.draws.clear();
    }
}

bool ActorGeometryCapture::CaptureDraw(ID3D12GraphicsCommandList* cmdList, const CapturedActorDraw& draw) noexcept {
    if (cmdList == nullptr) return false;
    if (draw.indexCountPerInst > 30000u || draw.instanceCount == 0u || draw.instanceCount > 512u ||
        draw.vbStride < 24u || draw.vbStride > 128u) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mDrawsMutex);
    auto& bucket = mCmdListDraws[cmdList];
    if (bucket.draws.capacity() < 32u) {
        bucket.draws.reserve(64u);
    }
    if (bucket.draws.size() < kMaxActorDrawsPerList) {
        bucket.draws.push_back(draw);
        return true;
    }
    return false;
}

void ActorGeometryCapture::ResetFrameCaptures() noexcept {
    std::lock_guard<std::mutex> lk(mDrawsMutex);
    mCmdListDraws.clear();
    mLastGbufBatches.clear();
    mDiagLogCount = 0u;
}

ActorBlasResult ActorGeometryCapture::DispatchAndBuildBlas(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12CommandList* const*  submittedLists,
    uint32_t                   actorStartIdx,
    uint32_t                   opaqueDoneIdx,
    const float                cameraPos[3],
    uint32_t                   frameSlot,
    bool                       writeGbuf,
    const float*               prevCameraPos
) noexcept {
    ActorBlasResult res{};
    mLastGbufBatches.clear();
    if (cmdList == nullptr || !mInitialized || submittedLists == nullptr || actorStartIdx > opaqueDoneIdx) {
        return res;
    }
    if (!core::SettingsStore::Instance().Snapshot().gpuActorShadows) {
        return res;
    }

    mFrameDraws.clear();
    auto& frameDraws = mFrameDraws;
    uint32_t matchedCmdLists = 0u;
    {
        std::lock_guard<std::mutex> lk(mDrawsMutex);
        for (uint32_t i = actorStartIdx; i <= opaqueDoneIdx; ++i) {
            auto* gcl = static_cast<ID3D12GraphicsCommandList*>(submittedLists[i]);
            auto it = mCmdListDraws.find(gcl);
            if (it != mCmdListDraws.end()) {
                if (!it->second.draws.empty()) {
                    ++matchedCmdLists;
                    for (const auto& d : it->second.draws) {
                        if (frameDraws.size() >= kMaxActorDraws) break;
                        frameDraws.push_back(d);
                    }
                    it->second.draws.clear();
                }
            }
        }
        // Reclaim empty buckets if map grew large (never evicts in-flight non-empty buckets for next frame!)
        if (mCmdListDraws.size() > 128u) {
            for (auto it = mCmdListDraws.begin(); it != mCmdListDraws.end(); ) {
                if (it->second.draws.empty()) it = mCmdListDraws.erase(it);
                else ++it;
            }
        }
    }
    const uint32_t drawCount = static_cast<uint32_t>(frameDraws.size());
    if (drawCount == 0u) {
        return res;
    }

    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> cmdList4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cmdList4)))) {
        return res;
    }

    // Validate draws & compute total triangle count
    uint32_t validDraws  = 0u;
    uint32_t totalTris   = 0u;
    uint32_t maxDrawTris = 0u;
    uint32_t instCount   = 0u;
    uint32_t nonInstCnt  = 0u;
    uint32_t rootCbvCnt  = 0u;
    uint32_t tblCbvCnt   = 0u;
    uint32_t firstPosFmt = 0u, firstBoneFmt = 0u, firstStride = 0u, firstModelBase = 8u, firstBonesBase = 28u;

    uint32_t validIndices[kMaxActorDraws]{};
    uint32_t triOffsets[kMaxActorDraws]{};
    uint32_t triCounts[kMaxActorDraws]{};

    for (uint32_t i = 0u; i < drawCount; ++i) {
        const auto& d = frameDraws[i];
        if (!d.layout.valid || d.cb0GpuVa == 0ull || d.vbGpuVa == 0ull ||
            d.vbSizeBytes == 0u || d.vbStride < 24u || d.vbStride > 128u ||
            d.indexCountPerInst > 30000u || d.instanceCount == 0u || d.instanceCount > 512u ||
            (d.cb0GpuVa & 3ull) != 0ull || (d.vbGpuVa & 3ull) != 0ull) {
            continue;
        }
        if (d.isIndexed && (d.ibGpuVa == 0ull || d.ibSizeBytes == 0u || (d.ibGpuVa & 3ull) != 0ull)) {
            continue;
        }
        const uint32_t trisPerInst = d.indexCountPerInst / 3u;
        const uint32_t insts       = std::max(d.instanceCount, 1u);
        const uint32_t tris        = trisPerInst * insts;
        if (tris == 0u || tris > 24000u || totalTris + tris > kMaxActorTris) {
            continue;
        }
        maxDrawTris = std::max(maxDrawTris, tris);
        if (validDraws == 0u) {
            firstPosFmt    = d.layout.posFmt;
            firstBoneFmt   = d.layout.boneFmt;
            firstStride    = d.vbStride;
            firstModelBase = d.layout.modelRegBase;
            firstBonesBase = d.layout.bonesRegBase;
        }
        if (d.layout.isInstanced) ++instCount; else ++nonInstCnt;
        if (d.cbvFromTable) ++tblCbvCnt; else ++rootCbvCnt;

        validIndices[validDraws] = i;
        triOffsets[validDraws]   = totalTris;
        triCounts[validDraws]    = tris;
        totalTris += tris;
        ++validDraws;
    }

    if (validDraws == 0u || totalTris == 0u) {
        return res;
    }

    // Transition mSkinnedVertBuffer (+ mSkinnedGbufVertBuffer) NON_PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS
    D3D12_RESOURCE_BARRIER bToUav[2]{};
    bToUav[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToUav[0].Transition.pResource   = mSkinnedVertBuffer.Get();
    bToUav[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bToUav[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bToUav[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bToUav[1]                        = bToUav[0];
    bToUav[1].Transition.pResource   = mSkinnedGbufVertBuffer.Get();
    cmdList->ResourceBarrier(writeGbuf ? 2u : 1u, bToUav);

    cmdList->SetComputeRootSignature(mRootSig.Get());
    cmdList->SetPipelineState(mPso.Get());
    cmdList->SetComputeRootUnorderedAccessView(5u, mSkinnedVertBuffer->GetGPUVirtualAddress());
    cmdList->SetComputeRootUnorderedAccessView(6u, mSkinnedGbufVertBuffer->GetGPUVirtualAddress());

    const float camDeltaX = (prevCameraPos != nullptr) ? (cameraPos[0] - prevCameraPos[0]) : 0.0f;
    const float camDeltaY = (prevCameraPos != nullptr) ? (cameraPos[1] - prevCameraPos[1]) : 0.0f;
    const float camDeltaZ = (prevCameraPos != nullptr) ? (cameraPos[2] - prevCameraPos[2]) : 0.0f;
    uint32_t gbufTrisUsed = 0u;

    const D3D12_GPU_VIRTUAL_ADDRESS dummyVa = mDummySrvBuffer->GetGPUVirtualAddress();
    for (uint32_t k = 0u; k < validDraws; ++k) {
        const auto& d = frameDraws[validIndices[k]];
        const bool emitGbuf = writeGbuf && d.isSimpleMode && d.layout.allowUnifiedGbuf &&
                              (d.albedoTex != nullptr) && (gbufTrisUsed + triCounts[k] <= kMaxGbufActorTris);
        ActorSkinConstants c{};
        c.triCount          = triCounts[k];
        c.startIndex        = d.startIndex;
        c.baseVertex        = d.baseVertex;
        c.startInstance     = d.startInstance;
        c.indexCountPerInst = d.indexCountPerInst;
        c.isIndexed         = d.isIndexed ? 1u : 0u;
        c.is16BitIndex      = d.is16BitIndex ? 1u : 0u;
        c.isInstanced       = (d.layout.isInstanced && d.instVbGpuVa != 0ull) ? 1u : 0u;
        c.vbStride          = d.vbStride;
        c.vbSizeBytes       = d.vbSizeBytes;
        c.posOffset         = d.layout.posOffset;
        c.posFmt            = d.layout.posFmt;
        c.boneOffset        = d.layout.boneOffset;
        c.boneFmt           = d.layout.boneFmt;
        c.hasBone           = d.layout.hasBone ? 1u : 0u;
        c.ibSizeBytes       = d.ibSizeBytes;
        c.instStride        = d.instVbStride;
        c.instSizeBytes     = d.instVbSizeBytes;
        c.instOff0          = d.layout.instOff0;
        c.instOff1          = d.layout.instOff1;
        c.instOff2          = d.layout.instOff2;
        c.outTriOffset      = triOffsets[k];
        c.coordMode         = 0u; // RenderDragon ActorPrepass u_model[0] is camera-relative
        c.bonesRegOff       = d.layout.bonesRegBase;
        c.camDeltaX         = camDeltaX;
        c.camDeltaY         = camDeltaY;
        c.camDeltaZ         = camDeltaZ;
        c.modelRegOff       = d.layout.modelRegBase;
        c.normOffset        = d.layout.normOffset;
        c.normFmt           = d.layout.normFmt;
        c.uvOffset          = d.layout.uvOffset;
        c.uvFmt             = d.layout.uvFmt;
        c.colorOffset       = d.layout.colorOffset;
        c.colorFmt          = d.layout.colorFmt;
        c.attrFlags         = (d.layout.hasNorm && d.layout.normSlot == d.layout.posSlot ? 1u : 0u) |
                              (d.layout.hasUv   && d.layout.uvSlot   == d.layout.posSlot ? 2u : 0u) |
                              (d.layout.hasColor && d.layout.colorSlot == d.layout.posSlot ? 4u : 0u) |
                              (emitGbuf ? 8u : 0u) |
                              (d.layout.isEntityMat ? 16u : 0u);
        c.uvAnimRegOff      = d.layout.uvAnimRegOff;
        c.gbufTriOffset     = gbufTrisUsed;
        c.packedPbr         = 0x000000B8u; // rough=0.72, metal=0, emis=0, sss=0

        if (emitGbuf) {
            SkinnedActorGbufBatch batch{};
            batch.firstVertex        = gbufTrisUsed * 3u;
            batch.vertexCount        = triCounts[k] * 3u;
            batch.cb1GpuVa           = d.cb1GpuVa;
            batch.albedoTex          = d.albedoTex;
            batch.albedoFmt          = d.albedoFmt;
            batch.albedoWidth        = d.albedoWidth;
            batch.albedoHeight       = d.albedoHeight;
            batch.albedoMipLevels    = d.albedoMipLevels;
            batch.secondaryTex       = d.secondaryTex;
            batch.secondaryFmt       = d.secondaryFmt;
            batch.secondaryMipLevels = d.secondaryMipLevels;
            batch.isEntityMat        = d.layout.isEntityMat;
            batch.actorMatKind       = d.layout.actorMatKind;
            batch.psHasDiscard       = d.layout.psHasDiscard;
            batch.psUseDiscardVal    = d.layout.psUseDiscardVal;
            batch.psUsesSecondaryTex = ((d.layout.psSrvMask & 0x02u) != 0u) && (d.secondaryTex != nullptr);
            batch.psRegsA            = static_cast<uint32_t>(d.layout.psOverlayReg) |
                                       (static_cast<uint32_t>(d.layout.psColorBasedReg) << 8u) |
                                       (static_cast<uint32_t>(d.layout.psMatColorReg) << 16u) |
                                       (static_cast<uint32_t>(d.layout.psChangeColorReg) << 24u);
            batch.psRegsB            = static_cast<uint32_t>(d.layout.psTintColorReg) |
                                       (static_cast<uint32_t>(d.layout.psGlintColorReg) << 8u) |
                                       (static_cast<uint32_t>(d.layout.psFpEpsOrDiscReg) << 16u) |
                                       (static_cast<uint32_t>(d.layout.psTintedAlphaReg) << 24u);
            mLastGbufBatches.push_back(std::move(batch));
            gbufTrisUsed += triCounts[k];
        }

        cmdList->SetComputeRoot32BitConstants(0u, 38u, &c, 0u);
        cmdList->SetComputeRootConstantBufferView(1u, d.cb0GpuVa);
        cmdList->SetComputeRootShaderResourceView(2u, d.vbGpuVa);
        cmdList->SetComputeRootShaderResourceView(3u, (d.isIndexed && d.ibGpuVa != 0ull) ? d.ibGpuVa : dummyVa);
        cmdList->SetComputeRootShaderResourceView(4u, (c.isInstanced != 0u) ? d.instVbGpuVa : dummyVa);
        cmdList->Dispatch((triCounts[k] + 63u) / 64u, 1u, 1u);
    }

    // Transition mSkinnedVertBuffer (+ mSkinnedGbufVertBuffer) UNORDERED_ACCESS -> NON_PIXEL_SHADER_RESOURCE
    D3D12_RESOURCE_BARRIER bToSrv[2] = { bToUav[0], bToUav[1] };
    std::swap(bToSrv[0].Transition.StateBefore, bToSrv[0].Transition.StateAfter);
    std::swap(bToSrv[1].Transition.StateBefore, bToSrv[1].Transition.StateAfter);
    cmdList->ResourceBarrier(writeGbuf ? 2u : 1u, bToSrv);

    // Build per-frame PREFER_FAST_BUILD dynamic entity BLAS
    const uint32_t blasSlot = frameSlot % kBlasSlots;
    D3D12_RAYTRACING_GEOMETRY_DESC gDesc{};
    gDesc.Type                                 = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    gDesc.Flags                                = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    gDesc.Triangles.VertexFormat               = DXGI_FORMAT_R32G32B32_FLOAT;
    gDesc.Triangles.VertexCount                = totalTris * 3u;
    gDesc.Triangles.VertexBuffer.StartAddress  = mSkinnedVertBuffer->GetGPUVirtualAddress();
    gDesc.Triangles.VertexBuffer.StrideInBytes = 12u;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
    buildDesc.Inputs.Type                      = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    buildDesc.Inputs.Flags                     = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    buildDesc.Inputs.NumDescs                  = 1u;
    buildDesc.Inputs.DescsLayout               = D3D12_ELEMENTS_LAYOUT_ARRAY;
    buildDesc.Inputs.pGeometryDescs            = &gDesc;
    buildDesc.DestAccelerationStructureData    = mActorBlasBuffer[blasSlot]->GetGPUVirtualAddress();
    buildDesc.ScratchAccelerationStructureData = mActorBlasScratch->GetGPUVirtualAddress();
    cmdList4->BuildRaytracingAccelerationStructure(&buildDesc, 0u, nullptr);

    D3D12_RESOURCE_BARRIER blasUav[2]{};
    blasUav[0].Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    blasUav[0].UAV.pResource = mActorBlasBuffer[blasSlot].Get();
    blasUav[1].Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    blasUav[1].UAV.pResource = mActorBlasScratch.Get();
    cmdList->ResourceBarrier(2u, blasUav);

    if (mDiagLogCount < 5u) {
        ++mDiagLogCount;
        char buf[320]{};
        uint32_t gbufWithDisc = 0u, gbufWithCb1 = 0u, gbufWithT1 = 0u;
        for (const auto& gb : mLastGbufBatches) {
            if (gb.psHasDiscard) ++gbufWithDisc;
            if (gb.cb1GpuVa != 0ull) ++gbufWithCb1;
            if (gb.psUsesSecondaryTex) ++gbufWithT1;
        }
        std::snprintf(
            buf, sizeof(buf),
            "[ACTOR_CAP] draws=%u valid=%u tris=%u gbuf=%zu(tris=%u disc=%u cb1=%u t1=%u) inst=%u nonInst=%u cbvSrc=(root:%u tbl:%u) posFmt=%u boneFmt=%u stride=%u modelBase=%u bonesBase=%u",
            drawCount, validDraws, totalTris, mLastGbufBatches.size(), gbufTrisUsed, gbufWithDisc, gbufWithCb1, gbufWithT1,
            instCount, nonInstCnt, rootCbvCnt, tblCbvCnt,
            firstPosFmt, firstBoneFmt, firstStride, firstModelBase, firstBonesBase
        );
        core::AsyncLogger::Instance().LogCalibration(buf);
    }
    static bool sLoggedSpike = false;
    if (!sLoggedSpike && (drawCount > 400u || totalTris > 60000u)) {
        sLoggedSpike = true;
        char sbuf[192]{};
        std::snprintf(
            sbuf, sizeof(sbuf),
            "[ACTOR_CAP_SPIKE] draws=%u valid=%u tris=%u cmdLists=%u maxDrawTris=%u",
            drawCount, validDraws, totalTris, matchedCmdLists, maxDrawTris
        );
        core::AsyncLogger::Instance().LogCalibration(sbuf);
    }

    res.blasVa       = buildDesc.DestAccelerationStructureData;
    res.triCount     = totalTris;
    res.drawCount    = validDraws;
    res.cmdListCount = matchedCmdLists;
    return res;
}

} // namespace vibrantpt::dxr
