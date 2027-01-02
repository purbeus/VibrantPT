#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace vibrantpt::dxr {

struct RootSlotLoc {
    uint8_t  paramIdx = 0xFFu; // 0xFF = not present in root signature
    uint8_t  isTable  = 0u;    // 0 = root descriptor, 1 = descriptor table
    uint16_t tableOff = 0u;    // descriptor offset from table start
};

struct RootSigBindingMap {
    RootSlotLoc cb0; // b0, space0 (VertexUniforms)
    RootSlotLoc cb1; // b1, space0 (FragmentUniforms)
    RootSlotLoc t0;  // t0, space0 (s_MatTexture / s_MatTexture0)
    RootSlotLoc t1;  // t1, space0 (s_MatTexture1)
    RootSlotLoc t2;  // t2, space0 (s_MatTexture2)
    bool        valid = false;
};

struct ActorPsoLayout {
    uint32_t posSlot    = 0u;
    uint32_t posOffset  = 0u;
    uint32_t posFmt     = 0u; // 0=R32G32B32_FLOAT, 1=R16G16B16A16_FLOAT, 2=R16G16B16A16_SNORM
    uint32_t boneSlot   = 0u;
    uint32_t boneOffset = 0u;
    uint32_t boneFmt    = 0u; // 0=R32_SINT/UINT, 1=R16_SINT/UINT, 2=R8G8B8A8_UINT, 3=R32_FLOAT
    bool     hasBone    = false;
    bool     isInstanced = false;
    uint32_t instSlot   = 1u;
    uint32_t instOff0   = 0u;  // TEXCOORD7
    uint32_t instOff1   = 16u; // TEXCOORD6
    uint32_t instOff2   = 32u; // TEXCOORD5
    uint32_t modelRegBase  = 8u;  // 8 (VV/ActorBase), 10 (Simple Actor*), 2 (Simple Entity)
    uint32_t bonesRegBase  = 28u; // 28 (VV PrevWorld), 24 (VV/ActorBase), 27 (Simple Actor*), 22 (Simple Entity)
    uint32_t normSlot      = 0u;
    uint32_t normOffset    = 0u;
    uint32_t normFmt       = 0u; // 0=R8G8B8A8_SNORM, 1=R32G32B32_FLOAT, 2=R16G16B16A16_SNORM, 3=R16G16B16A16_FLOAT, 4=R8G8B8A8_UNORM
    bool     hasNorm       = false;
    uint32_t uvSlot        = 0u;
    uint32_t uvOffset      = 0u;
    uint32_t uvFmt         = 0u; // 0=R32G32_FLOAT, 1=R16G16_UNORM, 2=R16G16_FLOAT
    bool     hasUv         = false;
    uint32_t colorSlot     = 0u;
    uint32_t colorOffset   = 0u;
    uint32_t colorFmt      = 0u; // 0=R8G8B8A8_UNORM, 1=R32G32B32A32_FLOAT, 2=R16G16B16A16_UNORM
    bool     hasColor      = false;
    uint32_t uvAnimRegOff     = 0xFFFFFFFFu; // Exact DXIL UVAnimation reg (61/13 Actor, 62/14 Glint, 57/9 Base, 55 Entity)
    bool     isEntityMat      = false;       // true for Entity.material.bin (chests, signs, paintings, shulkers, beds)
    bool     allowUnifiedGbuf = false;       // true for opaque/alpha-test unified Actor/Entity PSOs
    uint8_t  actorMatKind     = 0u;          // 0=Actor/ActorBase, 1=Entity, 2=ActorTint, 3=ActorGlint
    // Exact per-PSO PS reflection metadata (parsed from DXBC STAT+DXIL; 0xFF = uniform absent)
    bool     psReflected      = false;
    bool     psHasDiscard     = false;
    bool     psUseDiscardVal  = false;       // true for Entity (a <= DiscardValue), false for Actor (a < fpEps)
    uint8_t  psSrvMask        = 0u;          // bit0=t0, bit1=t1, bit2=t2
    uint8_t  psOverlayReg     = 0xFFu;
    uint8_t  psColorBasedReg  = 0xFFu;
    uint8_t  psMatColorReg    = 0xFFu;
    uint8_t  psChangeColorReg = 0xFFu;
    uint8_t  psTintColorReg   = 0xFFu;
    uint8_t  psGlintColorReg  = 0xFFu;
    uint8_t  psFpEpsOrDiscReg = 0xFFu;
    uint8_t  psTintedAlphaReg = 0xFFu;
    bool     valid            = false;
};

struct CapturedActorDraw {
    D3D12_GPU_VIRTUAL_ADDRESS              cb0GpuVa          = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS              cb1GpuVa          = 0ull; // Live FragmentUniforms CBV (OverlayColor, MatColor, MultiplicativeTintColor, GlintColor)
    D3D12_GPU_VIRTUAL_ADDRESS              vbGpuVa           = 0ull;
    uint32_t                               vbStride          = 0u;
    uint32_t                               vbSizeBytes       = 0u;
    D3D12_GPU_VIRTUAL_ADDRESS              ibGpuVa           = 0ull;
    uint32_t                               ibSizeBytes       = 0u;
    bool                                   is16BitIndex      = true;
    D3D12_GPU_VIRTUAL_ADDRESS              instVbGpuVa       = 0ull;
    uint32_t                               instVbStride      = 0u;
    uint32_t                               instVbSizeBytes   = 0u;
    uint32_t                               indexCountPerInst = 0u;
    uint32_t                               instanceCount     = 1u;
    uint32_t                               startIndex        = 0u;
    int32_t                                baseVertex        = 0;
    uint32_t                               startInstance     = 0u;
    bool                                   isIndexed         = true;
    bool                                   cbvFromTable      = false;
    bool                                   isSimpleMode      = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> albedoTex;
    DXGI_FORMAT                            albedoFmt         = DXGI_FORMAT_UNKNOWN;
    uint32_t                               albedoWidth       = 0u;
    uint32_t                               albedoHeight      = 0u;
    uint16_t                               albedoMipLevels   = 1u;
    Microsoft::WRL::ComPtr<ID3D12Resource> secondaryTex;     // t1: dye mask (ActorTint) or glint texture (ActorGlint)
    DXGI_FORMAT                            secondaryFmt      = DXGI_FORMAT_UNKNOWN;
    uint16_t                               secondaryMipLevels = 1u;
    ActorPsoLayout                         layout{};
};

/// Per-draw GPU-skinned G-buffer batch for SimpleGBufferFrontend unified actor rasterization (Track 2 Phase B).
struct SkinnedActorGbufBatch {
    uint32_t                               firstVertex        = 0u;
    uint32_t                               vertexCount        = 0u;
    D3D12_GPU_VIRTUAL_ADDRESS              cb1GpuVa           = 0ull;
    Microsoft::WRL::ComPtr<ID3D12Resource> albedoTex;
    DXGI_FORMAT                            albedoFmt          = DXGI_FORMAT_UNKNOWN;
    uint32_t                               albedoWidth        = 0u;
    uint32_t                               albedoHeight       = 0u;
    uint16_t                               albedoMipLevels    = 1u;
    Microsoft::WRL::ComPtr<ID3D12Resource> secondaryTex;
    DXGI_FORMAT                            secondaryFmt       = DXGI_FORMAT_UNKNOWN;
    uint16_t                               secondaryMipLevels = 1u;
    bool                                   isEntityMat        = false;
    uint8_t                                actorMatKind       = 0u;
    bool                                   psHasDiscard       = false;
    bool                                   psUseDiscardVal    = false;
    bool                                   psUsesSecondaryTex = false;
    uint32_t                               psRegsA            = 0xFFFFFFFFu; // [0..7]=ov, [8..15]=colorBased, [16..23]=matCol, [24..31]=changeCol
    uint32_t                               psRegsB            = 0xFFFFFFFFu; // [0..7]=tint, [8..15]=glint, [16..23]=fpEps/discVal, [24..31]=tintedAlpha
};

struct ActorBlasResult {
    D3D12_GPU_VIRTUAL_ADDRESS blasVa       = 0ull;
    uint32_t                  triCount     = 0u;
    uint32_t                  drawCount    = 0u;
    uint32_t                  cmdListCount = 0u;
};

/// Captures retail Bedrock ActorPrepass draws per-command-list, skins them on GPU via CSActorSkin,
/// and builds a single per-frame PREFER_FAST_BUILD dynamic entity BLAS.
class ActorGeometryCapture {
public:
    static constexpr uint32_t kMaxActorDraws        = 2048u;
    static constexpr uint32_t kMaxActorDrawsPerList = 1024u;
    static constexpr uint32_t kMaxActorTris         = 196608u;
    static constexpr uint32_t kMaxGbufActorTris     = 98304u;

    static ActorGeometryCapture& Instance() noexcept;

    bool Initialize(ID3D12Device* device) noexcept;
    void Shutdown() noexcept;

    void RegisterActorPso(
        ID3D12PipelineState*           pso,
        const D3D12_INPUT_LAYOUT_DESC& inputLayout,
        const D3D12_SHADER_BYTECODE&   vsBytecode,
        const D3D12_SHADER_BYTECODE&   psBytecode          = {},
        bool                           blendEnable         = false,
        uint32_t                       defaultModelRegBase = 8u,
        uint32_t                       defaultBonesRegBase = 24u,
        bool                           allowUnifiedGbuf    = false,
        uint8_t                        actorMatKind        = 0u
    ) noexcept;
    bool LookupActorPsoLayout(ID3D12PipelineState* pso, ActorPsoLayout& outLayout) const noexcept;

    /// Exact deserialized D3D12 root signature -> b0/b1/t0/t1/t2 slot map (zero scoring heuristics).
    void RegisterRootSignature(ID3D12RootSignature* rootSig, const void* blob, size_t blobLen) noexcept;
    bool LookupRootSignatureBindings(ID3D12RootSignature* rootSig, RootSigBindingMap& outMap) const noexcept;

    /// Lightweight CPU descriptor -> CBV GPU VA map for descriptor-table cb0 fallback.
    void RecordCbvDescriptor(SIZE_T cpuDescPtr, D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept;
    void CopyCbvDescriptors(SIZE_T dstStart, SIZE_T srcStart, uint32_t count, uint32_t incSize) noexcept;
    D3D12_GPU_VIRTUAL_ADDRESS LookupCbvDescriptor(SIZE_T cpuDescPtr) const noexcept;
    void ClearCbvDescriptorMap() noexcept;

    void OnCmdListReset(ID3D12GraphicsCommandList* cmdList) noexcept;
    bool CaptureDraw(ID3D12GraphicsCommandList* cmdList, const CapturedActorDraw& draw) noexcept;
    void ResetFrameCaptures() noexcept;
    void ResetAllCaptures() noexcept { ResetFrameCaptures(); }

    ActorBlasResult DispatchAndBuildBlas(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12CommandList* const*  submittedLists,
        uint32_t                   actorStartIdx,
        uint32_t                   opaqueDoneIdx,
        const float                cameraPos[3],
        uint32_t                   frameSlot,
        bool                       writeGbuf     = false,
        const float*               prevCameraPos = nullptr
    ) noexcept;

    [[nodiscard]] ID3D12Resource* SkinnedGbufVertBuffer() const noexcept { return mSkinnedGbufVertBuffer.Get(); }
    [[nodiscard]] const std::vector<SkinnedActorGbufBatch>& LastGbufBatches() const noexcept { return mLastGbufBatches; }
    void ClearLastGbufBatches() noexcept { mLastGbufBatches.clear(); }

private:
    ActorGeometryCapture() = default;

    static constexpr uint32_t kBlasSlots = 4u;

    Microsoft::WRL::ComPtr<ID3D12Device>        mDevice;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mPso;
    Microsoft::WRL::ComPtr<ID3D12Resource>      mSkinnedVertBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource>      mSkinnedGbufVertBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource>      mDummySrvBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource>      mActorBlasBuffer[kBlasSlots];
    Microsoft::WRL::ComPtr<ID3D12Resource>      mActorBlasScratch;
    uint64_t                                    mBlasScratchBytes = 0ull;
    bool                                        mInitialized      = false;
    std::vector<SkinnedActorGbufBatch>          mLastGbufBatches;

    mutable std::shared_mutex                                   mPsoMutex;
    std::unordered_map<ID3D12PipelineState*, ActorPsoLayout>    mPsoLayouts;
    std::atomic<uint64_t>                                       mPsoLayoutVersion{ 1ull };

    mutable std::shared_mutex                                       mRootSigMutex;
    std::unordered_map<ID3D12RootSignature*, RootSigBindingMap>     mRootSigMaps;
    std::atomic<uint64_t>                                           mRootSigVersion{ 1ull };

    mutable std::shared_mutex                                   mCbvMutex;
    std::unordered_map<SIZE_T, D3D12_GPU_VIRTUAL_ADDRESS>       mCpuCbvMap;

    struct CmdListBucket {
        std::vector<CapturedActorDraw> draws;
    };
    std::mutex                                                      mDrawsMutex;
    std::unordered_map<ID3D12GraphicsCommandList*, CmdListBucket>   mCmdListDraws;
    std::vector<CapturedActorDraw>                                  mFrameDraws;
    uint32_t                                                        mDiagLogCount = 0u;
};

} // namespace vibrantpt::dxr
