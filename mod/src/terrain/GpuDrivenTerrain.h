#pragma once

#include "camera/HaltonJitter.h"
#include "dxr/ChunkGeometryPool.h"
#include "terrain/TerrainAtlasCapture.h"

#include <cstdint>
#include <d3d12.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>

namespace vibrantpt::terrain {

// ============================================================================
// GPU Structs Matching terrain_cull.hlsl & terrain_render.hlsl 1:1
// ============================================================================

/// 24-byte vertex-pulled voxel face quad stored in the persistent GPU quad arena.
/// Carries zero baked vertex AO, explicit 16-bit blockId, and full atlas/fallback PBR metadata.
struct alignas(4) TerrainQuad {
    uint32_t packedPosSize  = 0u; // [0..4]=lx, [5..9]=ly, [10..14]=lz, [15..18]=spanU-1, [19..22]=spanV-1, [23..25]=faceDir, [26..31]=matFlags6
    uint32_t packedBlockPbr = 0u; // [0..15]=blockId16, [16..23]=rough8, [24..27]=emissive4, [28..31]=metal4
    uint32_t packedTintSss  = 0u; // [0..7]=tintR, [8..15]=tintG, [16..23]=tintB, [24..27]=sss4, [28..31]=skyLight4
    uint32_t packedUvOrigin = 0u; // [0..15]=u0(UNORM16), [16..31]=v0(UNORM16)
    uint32_t packedUvExtent = 0u; // [0..15]=du(UNORM16), [16..31]=dv(UNORM16)
    uint32_t subchunkSlot   = 0u; // Index into SubchunkGpuDesc StructuredBuffer
};
static_assert(sizeof(TerrainQuad) == 24u, "TerrainQuad must be 24 bytes (matches terrain_render.hlsl)");

/// 32-byte per-subchunk descriptor consumed by CSCullChunks and VSTerrain.
struct alignas(16) SubchunkGpuDesc {
    float    origin[3]{ 0.0f, 0.0f, 0.0f };
    uint32_t quadOffset = 0u;
    uint32_t quadCount  = 0u;
    uint32_t flags      = 0u; // Bit 0: active, Bit 1: cutout, Bit 2: water, Bit 3: customFallback
    float    boundsMinY = 0.0f;
    float    boundsMaxY = 16.0f;
};
static_assert(sizeof(SubchunkGpuDesc) == 32u, "SubchunkGpuDesc must be 32 bytes (matches terrain_cull.hlsl)");

inline constexpr uint32_t kSubchunkFlagActive         = 1u << 0;
inline constexpr uint32_t kSubchunkFlagHasCutout      = 1u << 1;
inline constexpr uint32_t kSubchunkFlagHasWater       = 1u << 2;
inline constexpr uint32_t kSubchunkFlagCustomFallback = 1u << 3; // Custom Marketplace minecraft:geometry blocks present

/// TerrainQuad::packedPosSize[26..31] bit flags (matches terrain_render.hlsl TQUAD_FLAG_*).
inline constexpr uint32_t kTerrainQuadFlagCutout     = 1u << 0;
inline constexpr uint32_t kTerrainQuadFlagWater      = 1u << 1;
inline constexpr uint32_t kTerrainQuadFlagFoliage    = 1u << 2;
inline constexpr uint32_t kTerrainQuadFlagBiomeTint  = 1u << 3;
inline constexpr uint32_t kTerrainQuadFlagMetallic   = 1u << 4;
inline constexpr uint32_t kTerrainQuadFlagSubsurface = 1u << 5;

/// Helper to pack a single axis-aligned voxel face into a 24-byte TerrainQuad.
[[nodiscard]] inline TerrainQuad PackTerrainQuad(
    uint32_t lx,
    uint32_t ly,
    uint32_t lz,
    uint32_t spanU,
    uint32_t spanV,
    uint32_t faceDir,
    uint32_t matFlags6,
    uint16_t blockId16,
    uint8_t  roughness8,
    uint8_t  emissive4,
    uint8_t  metalness4,
    uint32_t tintRgb24,
    uint8_t  subsurface4,
    uint8_t  skyLight4,
    uint16_t u0Unorm16,
    uint16_t v0Unorm16,
    uint16_t duUnorm16,
    uint16_t dvUnorm16,
    uint32_t subchunkSlot = 0u
) noexcept {
    TerrainQuad q{};
    const uint32_t su = (spanU > 0u ? (spanU - 1u) : 0u) & 15u;
    const uint32_t sv = (spanV > 0u ? (spanV - 1u) : 0u) & 15u;
    q.packedPosSize =
        (lx & 31u) |
        ((ly & 31u) << 5u) |
        ((lz & 31u) << 10u) |
        (su << 15u) |
        (sv << 19u) |
        ((faceDir & 7u) << 23u) |
        ((matFlags6 & 63u) << 26u);
    q.packedBlockPbr =
        static_cast<uint32_t>(blockId16) |
        (static_cast<uint32_t>(roughness8) << 16u) |
        (static_cast<uint32_t>(emissive4 & 15u) << 24u) |
        (static_cast<uint32_t>(metalness4 & 15u) << 28u);
    q.packedTintSss =
        (tintRgb24 & 0x00FFFFFFu) |
        (static_cast<uint32_t>(subsurface4 & 15u) << 24u) |
        (static_cast<uint32_t>(skyLight4 & 15u) << 28u);
    q.packedUvOrigin = static_cast<uint32_t>(u0Unorm16) | (static_cast<uint32_t>(v0Unorm16) << 16u);
    q.packedUvExtent = static_cast<uint32_t>(duUnorm16) | (static_cast<uint32_t>(dvUnorm16) << 16u);
    q.subchunkSlot   = subchunkSlot;
    return q;
}

/// Optional explicit DXIL bytecode overrides (falls back to xmake-generated headers when null).
struct TerrainShaderBytecodes {
    D3D12_SHADER_BYTECODE cullCs{};
    D3D12_SHADER_BYTECODE hizCs{};
    D3D12_SHADER_BYTECODE terrainVs{};
    D3D12_SHADER_BYTECODE terrainPs{};
    D3D12_SHADER_BYTECODE depthBlitVs{};
    D3D12_SHADER_BYTECODE depthBlitPs{};
};

/// Configuration for GpuDrivenTerrain (default budget fits comfortably inside LowVram4GB limits).
struct GpuDrivenTerrainConfig {
    uint32_t maxQuads          = 2u * 1024u * 1024u; // 2M quads = 48 MB persistent GPU arena
    uint32_t maxSubchunkSlots  = 32768u;             // 32K subchunk slots (1 MB desc + 512 KB indirect args)
    uint32_t stagingRingBytes  = 8u * 1024u * 1024u; // 8 MB total (2 MB per async frame slot)
    float    maxDrawDistBlocks = 0.0f;               // 0 = unlimited (frustum + Hi-Z only)
    float    hizDepthBias      = 0.0005f;            // Conservative Reverse-Z occlusion bias
    bool     enableHiZCulling  = true;
};

/// Render target bindings for GpuDrivenTerrain::CullAndRender (5 semantic G-buffer MRTs + Reverse-Z D32F).
struct TerrainRenderTargets {
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[5]{}; // colortex1, colortex2, colortex3, colortex4, semanticMat
    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};     // Reverse-Z D32_FLOAT
    ID3D12Resource*             depthResource = nullptr; // R32_TYPELESS / D32_FLOAT for Hi-Z & depth blit
    uint32_t                    width         = 0u;
    uint32_t                    height        = 0u;
};

struct TerrainGpuStats {
    uint32_t activeSubchunks       = 0u;
    uint32_t slotHighWater         = 0u;
    uint32_t usedQuads             = 0u;
    uint32_t capacityQuads         = 0u;
    uint32_t pendingUploads        = 0u;
    uint32_t retiredRanges         = 0u;
    uint32_t customFallbackChunks  = 0u;
    bool     hizReady              = false;
};

/// Phase 5A — GPU-Driven Terrain Engine:
///   - Persistent GPU quad arena (StructuredBuffer<TerrainQuad>) with coalescing free-list + fence-safe retirement
///   - Subchunk slot allocator (32K slots) with fence-safe slot recycling
///   - Previous-frame conservative min-depth Reverse-Z Hi-Z pyramid (CSBuildHiZ)
///   - Frustum + Hi-Z culling compute shader (CSCullChunks) emitting ExecuteIndirect D3D12_DRAW_ARGUMENTS
///   - Single-draw ExecuteIndirect submission onto Reverse-Z D32_FLOAT + 5 semantic G-buffer MRTs
///   - ~0.05 ms fullscreen Reverse-Z D32_FLOAT -> Mojang D24_UNORM_S8_UINT depth blit
class GpuDrivenTerrain {
public:
    GpuDrivenTerrain() = default;
    ~GpuDrivenTerrain() { Shutdown(); }

    GpuDrivenTerrain(const GpuDrivenTerrain&)            = delete;
    GpuDrivenTerrain& operator=(const GpuDrivenTerrain&) = delete;

    bool Initialize(
        ID3D12Device*                 device,
        const GpuDrivenTerrainConfig& config    = GpuDrivenTerrainConfig{},
        const TerrainShaderBytecodes* bytecodes = nullptr
    ) noexcept;
    void Shutdown() noexcept;

    /// Ensures ping-pong Hi-Z R32_FLOAT mip pyramid matches internal render dimensions.
    bool EnsureHiZResources(uint32_t width, uint32_t height) noexcept;

    /// Queues a subchunk's packed voxel quads for GPU arena upload (thread-safe; zero render-thread stall).
    bool QueueSubchunkUpload(
        const dxr::SubchunkKey& key,
        std::vector<TerrainQuad> quads,
        float                    boundsMinY,
        float                    boundsMaxY,
        uint32_t                 subchunkFlags,
        uint64_t                 currentFenceValue
    ) noexcept;

    /// Convenience converter: builds TerrainQuad slices from a shared ChunkGeometryPool SubchunkMeshData
    /// (allowing one background subchunk mesher to feed both DXR BLAS and GPU-driven primary terrain).
    bool QueueSubchunkFromMesh(
        const dxr::SubchunkKey&      key,
        const dxr::SubchunkMeshData& mesh,
        uint64_t                     currentFenceValue
    ) noexcept;

    /// Retires a subchunk's GPU quad slice and slot behind retireFenceValue.
    void RemoveSubchunk(const dxr::SubchunkKey& key, uint64_t retireFenceValue) noexcept;

    /// Clears all active subchunks cleanly on world switch (retiring GPU ranges behind retireFenceValue).
    void ClearAllSubchunks(uint64_t retireFenceValue) noexcept;

    /// Reclaims retired quad ranges and subchunk slots whose GPU fence has completed.
    void ReclaimRetired(uint64_t completedFenceValue) noexcept;

    /// Records staged CopyBufferRegion uploads for dirty subchunks onto cmdList.
    uint32_t FlushUploads(
        ID3D12GraphicsCommandList* cmdList,
        uint32_t                   frameSlot,
        uint64_t                   submitFenceValue
    ) noexcept;

    /// Executes CSCullChunks + single-draw ExecuteIndirect terrain pass onto Reverse-Z D32_FLOAT + 5 MRTs.
    bool CullAndRender(
        ID3D12GraphicsCommandList*          cmdList,
        const TerrainRenderTargets&         targets,
        const camera::CameraHistoryTracker& camera,
        const camera::JitterSample&         jitter,
        const TerrainAtlasCapture&          atlasCapture,
        uint32_t                            frameIndex,
        uint32_t                            frameSlot
    ) noexcept;

    /// Generates conservative min-depth Reverse-Z Hi-Z mip pyramid from customDepthD32f for next frame's culling.
    bool BuildHiZ(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource*            customDepthD32f,
        D3D12_RESOURCE_STATES      depthStateBefore,
        D3D12_RESOURCE_STATES      depthStateAfter,
        uint32_t                   depthWidth,
        uint32_t                   depthHeight,
        uint32_t                   frameSlot
    ) noexcept;

    /// Runs the ~0.05 ms fullscreen Reverse-Z D32_FLOAT -> Mojang D24_UNORM_S8_UINT depth blit pass
    /// so Mojang's mobs, block entities, particles, held items, and HUD occlude behind custom terrain.
    bool BlitReverseZToD24S8(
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
        bool                       discardSky = false,
        float                      depthBias  = 0.0f
    ) noexcept;

    /// Returns true if a subchunk requires Mojang's thin custom-geometry fallback queue
    /// (e.g. Marketplace data-driven minecraft:geometry blocks).
    [[nodiscard]] bool HasCustomFallback(const dxr::SubchunkKey& key) const noexcept;

    /// Helper: converts a row-major D3D ViewProj matrix into Reverse-Z (no-op if already Reverse-Z).
    static void ConvertToReverseZViewProj(
        const float srcRowMajor[16],
        bool        srcAlreadyReverseZ,
        float       dstRowMajor[16]
    ) noexcept;

    /// Helper: extracts 6 normalized inward frustum planes from a Reverse-Z row-major ViewProj matrix.
    static void ExtractReverseZFrustumPlanes(
        const float revZViewProjRowMajor[16],
        float       outPlanes[6][4]
    ) noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept { return mInitialized; }
    [[nodiscard]] bool ArePipelinesReady() const noexcept {
        return mCullPso != nullptr && mHiZPso != nullptr && mTerrainPso != nullptr && mDepthBlitPso != nullptr;
    }
    [[nodiscard]] TerrainGpuStats Stats() const noexcept;
    [[nodiscard]] ID3D12Resource* QuadArenaResource() const noexcept { return mQuadArenaBuf.Get(); }
    [[nodiscard]] ID3D12Resource* SubchunkDescResource() const noexcept { return mSubchunkDescBuf.Get(); }

private:
    static constexpr uint32_t kFrameSlots       = 4u;
    static constexpr uint32_t kMaxHiZMips       = 12u;
    static constexpr uint32_t kCullCbSlotBytes  = 512u; // >= 288 B, 256B aligned
    static constexpr uint32_t kFrameCbSlotBytes = 256u; // == 256 B

    // CB layouts matching HLSL byte-for-byte
    struct alignas(16) TerrainCullCBData {
        float    viewProj[16];
        float    prevViewProj[16];
        float    frustumPlanes[6][4];
        float    cameraPos[4];
        float    prevCameraPos[4];
        uint32_t hiZSize[2];
        uint32_t hiZMipCount;
        uint32_t subchunkCount;
        uint32_t enableHiZ;
        float    hiZDepthBias;
        float    maxDrawDistSq;
        uint32_t cullFlags;
    };
    static_assert(sizeof(TerrainCullCBData) == 288u, "TerrainCullCBData must match terrain_cull.hlsl (288 B)");

    struct alignas(16) HiZBuildCBData {
        uint32_t srcDims[2];
        uint32_t dstDims[2];
        uint32_t srcMip;
        uint32_t isCopyPass;
        uint32_t pad0;
        uint32_t pad1;
    };
    static_assert(sizeof(HiZBuildCBData) == 32u, "HiZBuildCBData must be 8 DWORDs");

    struct alignas(16) TerrainFrameCBData {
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
    static_assert(sizeof(TerrainFrameCBData) == 256u, "TerrainFrameCBData must match terrain_render.hlsl (256 B)");

    struct alignas(16) DepthBlitCBData {
        float    srcNear;
        float    srcFar;
        float    dstNear;
        float    dstFar;
        uint32_t flags;
        uint32_t srcWidth;
        uint32_t srcHeight;
        float    depthBias;
    };
    static_assert(sizeof(DepthBlitCBData) == 32u, "DepthBlitCBData must be 8 DWORDs");

    struct QuadRange {
        uint32_t offsetQuads = 0u;
        uint32_t countQuads  = 0u;
        [[nodiscard]] bool Valid() const noexcept { return countQuads > 0u; }
    };

    class QuadRangeAllocator {
    public:
        void Reset(uint32_t totalQuads) noexcept;
        [[nodiscard]] QuadRange Allocate(uint32_t quadCount) noexcept;
        void Free(QuadRange range) noexcept;
        [[nodiscard]] uint32_t UsedQuads() const noexcept { return mUsedQuads; }
        [[nodiscard]] uint32_t CapacityQuads() const noexcept { return mCapacityQuads; }
    private:
        std::vector<QuadRange> mFreeRanges;
        uint32_t               mCapacityQuads = 0u;
        uint32_t               mUsedQuads     = 0u;
    };

    struct SubchunkSlotRecord {
        uint32_t        slotIndex = 0xFFFFFFFFu;
        QuadRange       quadRange{};
        SubchunkGpuDesc desc{};
    };

    struct PendingSubchunkUpload {
        dxr::SubchunkKey         key{};
        std::vector<TerrainQuad> quads;
        float                    boundsMinY = 0.0f;
        float                    boundsMaxY = 16.0f;
        uint32_t                 flags      = 0u;
        bool                     isRemove   = false;
        uint64_t                 retireFence = 0ull;
    };

    struct RetiredQuadRange {
        QuadRange range{};
        uint64_t  retireFence = 0ull;
    };

    struct RetiredSubchunkSlot {
        uint32_t slotIndex   = 0xFFFFFFFFu;
        uint64_t retireFence = 0ull;
    };

    bool CreateRootSignaturesAndPsos(const TerrainShaderBytecodes* bytecodes) noexcept;
    bool CreateCommandSignature() noexcept;
    bool CreateCoreBuffers() noexcept;
    bool CreateDescriptorHeaps() noexcept;

    uint32_t AcquireSubchunkSlotLocked() noexcept;
    void     ReleaseHiZResources() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device>           mDevice;
    GpuDrivenTerrainConfig                         mConfig{};
    bool                                           mInitialized = false;

    // Root signatures & PSOs
    Microsoft::WRL::ComPtr<ID3D12RootSignature>    mCullRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>    mCullPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>    mHiZRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>    mHiZPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>    mTerrainRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>    mTerrainPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>    mDepthBlitRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>    mDepthBlitPso;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> mCommandSignature;

    // Persistent GPU buffers
    Microsoft::WRL::ComPtr<ID3D12Resource>         mQuadArenaBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mSubchunkDescBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mIndirectArgsBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mIndirectCountBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mZeroCounterUpload;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mStagingBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mCullCbUpload;
    Microsoft::WRL::ComPtr<ID3D12Resource>         mFrameCbUpload;
    uint8_t*                                       mMappedStaging = nullptr;
    uint8_t*                                       mMappedCullCb  = nullptr;
    uint8_t*                                       mMappedFrameCb = nullptr;

    D3D12_RESOURCE_STATES mIndirectArgsState  = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    D3D12_RESOURCE_STATES mIndirectCountState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;

    // Ping-pong Hi-Z R32_FLOAT mip pyramid
    Microsoft::WRL::ComPtr<ID3D12Resource>         mHiZTex[2];
    D3D12_RESOURCE_STATES                          mHiZState[2]{
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    };
    uint32_t mHiZWidth        = 0u;
    uint32_t mHiZHeight       = 0u;
    uint32_t mHiZMipCount     = 0u;
    uint32_t mCurrHiZIdx      = 0u;
    bool     mHasPrevHiZValid = false;
    std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Resource>, uint32_t>> mDeferredHiZReleases;

    // Shader-visible CBV/SRV/UAV descriptor heap + transient DSV heap for D24S8 depth blit
    // Layout per frame slot (kDescriptorsPerSlot = 36):
    //   [0..2]  : Cull pass (t0=Subchunks, t1=PrevHiZ, u0=VisibleDraws+Count)
    //   [3..7]  : Terrain render pass (t0=QuadArena, t1=Subchunks, t2=AlbedoAtlas, t3=MersAtlas, t4=NormalAtlas)
    //   [8]     : Depth blit SRV (t0=SrcReverseZDepth)
    //   [9..32] : Hi-Z build pairs (12 mips x 2 descriptors: t0=src, u0=dst)
    static constexpr uint32_t kDescriptorsPerSlot = 36u;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>   mSrvUavHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>   mBlitDsvHeap;
    uint32_t                                       mSrvUavIncSize = 0u;
    uint32_t                                       mDsvIncSize    = 0u;

    // CPU-side allocator & subchunk tracking
    mutable std::mutex                                                             mAllocMutex;
    QuadRangeAllocator                                                             mQuadAllocator;
    std::unordered_map<dxr::SubchunkKey, SubchunkSlotRecord, dxr::SubchunkKeyHash> mSubchunkMap;
    std::unordered_set<dxr::SubchunkKey, dxr::SubchunkKeyHash>                     mCustomFallbackSet;
    std::vector<uint32_t>                                                          mFreeSlots;
    std::vector<PendingSubchunkUpload>                                             mPendingUploads;
    std::vector<RetiredQuadRange>                                                  mRetiredQuads;
    std::vector<RetiredSubchunkSlot>                                               mRetiredSlots;
    uint32_t                                                                       mSlotHighWater = 0u;
};

} // namespace vibrantpt::terrain
