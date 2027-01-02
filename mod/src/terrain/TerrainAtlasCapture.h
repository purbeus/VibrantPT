#pragma once

#include "interop/BedrockHostApiV1.h"

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <wrl/client.h>

namespace vibrantpt::terrain {

/// Face direction convention shared across TerrainAtlasCapture, GpuDrivenTerrain, and terrain_render.hlsl.
enum class FaceDirection : uint8_t {
    PosY = 0u, // Top
    NegY = 1u, // Bottom
    PosX = 2u, // East
    NegX = 3u, // West
    PosZ = 4u, // South
    NegZ = 5u, // North
    Count = 6u
};

/// Resolved UV tile and PBR fallback properties for a (blockId16, faceDir) pair.
struct BlockAtlasUvEntry {
    uint16_t u0Unorm16     = 0u;
    uint16_t v0Unorm16     = 0u;
    uint16_t duUnorm16     = 0u;
    uint16_t dvUnorm16     = 0u;
    uint32_t fallbackRgb24 = 0x00808080u; // 0x00RRGGBB unpolluted albedo fallback (BlockVisualRegistry)
    uint32_t cutoutMaskId  = 0u;
    uint8_t  roughness8    = 218u;        // ~0.85 default matte terrain
    uint8_t  metalness4    = 0u;          // 0..15
    uint8_t  emissive4     = 0u;          // 0..15
    uint8_t  subsurface4   = 0u;          // 0..15
    uint8_t  quadFlags6    = 0u;          // TerrainQuad::packedPosSize[26..31]
    uint8_t  valid         = 0u;
};

/// Snapshot of live GPU-resident terrain atlases intercepted directly from RenderDragon D3D12 calls.
/// Zero disk archive decryption: works identically for vanilla, third-party, and encrypted Marketplace packs.
struct CapturedAtlasBindings {
    Microsoft::WRL::ComPtr<ID3D12Resource> albedoResource;
    Microsoft::WRL::ComPtr<ID3D12Resource> mersResource;
    Microsoft::WRL::ComPtr<ID3D12Resource> normalResource;

    DXGI_FORMAT albedoFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT mersFormat   = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT normalFormat = DXGI_FORMAT_UNKNOWN;

    uint32_t albedoWidth  = 0u;
    uint32_t albedoHeight = 0u;
    uint16_t albedoMips   = 1u;

    uint32_t mersWidth    = 0u;
    uint32_t mersHeight   = 0u;

    uint32_t normalWidth  = 0u;
    uint32_t normalHeight = 0u;

    uint64_t revision     = 0ull;
    uint32_t albedoScore  = 0u;
    uint32_t mersScore    = 0u;
    uint32_t normalScore  = 0u;

    [[nodiscard]] bool HasAlbedo() const noexcept {
        return albedoResource != nullptr && albedoWidth >= 512u && albedoHeight >= 256u;
    }
    [[nodiscard]] bool HasMers() const noexcept {
        return mersResource != nullptr && mersWidth >= 256u && mersHeight >= 256u;
    }
    [[nodiscard]] bool HasNormal() const noexcept {
        return normalResource != nullptr && normalWidth >= 256u && normalHeight >= 256u;
    }
};

/// Phase 5B — Live `atlas.terrain` + MERS/Normal GPU SRV Interceptor + BlockVisualRegistry Fallback.
///
/// Hooks D3D12 resource creation, CreateShaderResourceView, and CopyTextureRegion to identify
/// Mojang's already-decrypted live GPU terrain atlases via resolution/format/aspect/upload-pattern
/// signature scoring, while maintaining an in-memory blockId -> UV/PBR table backed by
/// BedrockInjector's BedrockHostApiV2 BlockVisualRegistry for fallback shading.
class TerrainAtlasCapture {
public:
    static TerrainAtlasCapture& Instance() noexcept;

    bool Initialize(ID3D12Device* device) noexcept;
    void Shutdown() noexcept;

    /// Caches texture metadata once on ID3D12Device::CreateCommittedResource (zero hot-path GetDesc).
    void OnCreateCommittedResource(
        ID3D12Resource*            resource,
        const D3D12_RESOURCE_DESC& desc
    ) noexcept;

    /// Inspects newly created 2D SRVs for `atlas.terrain`, MERS, and Normal atlas signatures.
    void OnCreateShaderResourceView(
        ID3D12Device*                         device,
        ID3D12Resource*                       resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        D3D12_CPU_DESCRIPTOR_HANDLE           destDescriptor
    ) noexcept;

    /// Tracks sub-rect GPU texture uploads / animated flipbook copies into candidate terrain atlases.
    void OnCopyTextureRegion(
        ID3D12GraphicsCommandList*        cmdList,
        const D3D12_TEXTURE_COPY_LOCATION* dst,
        UINT                              dstX,
        UINT                              dstY,
        UINT                              dstZ,
        const D3D12_TEXTURE_COPY_LOCATION* src,
        const D3D12_BOX*                  srcBox
    ) noexcept;

    /// Lightweight CPU descriptor -> Texture2D resource map for deterministic terrain PSO SRV latching.
    void CopySrvDescriptors(SIZE_T dstStart, SIZE_T srcStart, uint32_t count, uint32_t incSize) noexcept;
    struct SrvTexMeta {
        ID3D12Resource* resource   = nullptr;
        uint32_t        width      = 0u;
        uint32_t        height     = 0u;
        uint16_t        mipLevels  = 1u;
        DXGI_FORMAT     format     = DXGI_FORMAT_UNKNOWN;
        uint64_t        seenSeq    = 0ull;
        bool            isRtDsvUav = false;
    };
    [[nodiscard]] ID3D12Resource* LookupSrvDescriptor(SIZE_T cpuDescPtr) const noexcept;
    [[nodiscard]] bool LookupSrvDescriptorMeta(SIZE_T cpuDescPtr, SrvTexMeta& outMeta) const noexcept;
    [[nodiscard]] bool HasConfirmedAlbedo() const noexcept { return mHasConfirmedAlbedo.load(std::memory_order_acquire); }

    /// Deterministic latch called when a verified terrain PSO draw binds its atlas SRVs.
    void ConfirmBoundTerrainAtlases(
        ID3D12Resource* albedoRes,
        ID3D12Resource* mersRes   = nullptr,
        ID3D12Resource* normalRes = nullptr
    ) noexcept;

    /// Clears live resource pointers on world switch or swapchain resize so stale COM pointers are never dereferenced.
    void OnWorldReset() noexcept;
    void OnBeforeResize() noexcept;

    /// Returns a thread-safe snapshot of currently latched GPU atlas resources.
    [[nodiscard]] CapturedAtlasBindings Snapshot() const noexcept;

    /// Writes 3 consecutive Texture2D SRVs at srvBase:
    ///   [0] = live atlas.terrain (or 1x1 white dummy)
    ///   [1] = live MERS atlas    (or 1x1 default dielectric dummy)
    ///   [2] = live Normal atlas  (or 1x1 flat normal dummy)
    /// Returns bitmask: bit0=hasAlbedo, bit1=hasMers, bit2=hasNormal.
    uint32_t WriteAtlasSrvs(
        ID3D12Device*               device,
        D3D12_CPU_DESCRIPTOR_HANDLE srvBase,
        uint32_t                    descriptorIncSize
    ) const noexcept;

    /// Registers a runtime-resolved UV tile from Bedrock's in-memory TextureUVCoordinateSet / TerrainTextureAtlas.
    void RegisterBlockFaceUv(
        uint16_t                 blockId,
        uint8_t                  faceDir,
        const BlockAtlasUvEntry& entry
    ) noexcept;

    /// Registers the same UV tile for all 6 faces of a blockId.
    void RegisterBlockUniformUv(
        uint16_t                 blockId,
        const BlockAtlasUvEntry& entry
    ) noexcept;

    /// Queries BedrockHostApiV2 (BedrockInjector::BlockVisualRegistry) for fallback albedo/flags/cutout
    /// when a block has no runtime UV entry yet or before atlas.terrain is latched.
    bool PopulateBlockFallbackFromHostApi(
        uint16_t    blockId,
        const char* fullBlockName
    ) noexcept;

    /// Looks up the best available UV + fallback PBR entry for (blockId, faceDir).
    [[nodiscard]] BlockAtlasUvEntry LookupBlockFace(
        uint16_t blockId,
        uint8_t  faceDir
    ) const noexcept;

    /// Binds or refreshes the BedrockHostApiV2 pointer from BedrockInjector.dll.
    void BindHostApiV2(const BedrockHostApiV2* hostApi) noexcept;

    [[nodiscard]] uint64_t AtlasRevision() const noexcept {
        return mAtlasRevision.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t TrackedCandidateCount() const noexcept {
        return mTrackedCandidateCount.load(std::memory_order_relaxed);
    }

private:
    TerrainAtlasCapture() = default;

    enum class AtlasRole : uint8_t {
        None   = 0u,
        Albedo = 1u,
        Mers   = 2u,
        Normal = 3u
    };

    struct TrackedTexInfo {
        uint32_t    width          = 0u;
        uint32_t    height         = 0u;
        uint16_t    mipLevels      = 1u;
        uint16_t    arraySize      = 1u;
        DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT srvFormat      = DXGI_FORMAT_UNKNOWN;
        uint32_t    subRectCopies  = 0u;
        uint32_t    fullCopies     = 0u;
        uint64_t    firstSeenSeq   = 0ull;
        uint64_t    lastCopySeq    = 0ull;
        uint32_t    albedoScore    = 0u;
        uint32_t    mersScore      = 0u;
        uint32_t    normalScore    = 0u;
        AtlasRole   assignedRole   = AtlasRole::None;
        bool        isRenderTarget = false;
        bool        isDepthStencil = false;
        bool        isUav          = false;
    };

    static bool IsPowerOfTwo(uint32_t v) noexcept {
        return v > 0u && (v & (v - 1u)) == 0u;
    }
    static bool IsSupportedAtlasFormat(DXGI_FORMAT fmt) noexcept;
    static bool IsSrgbFormat(DXGI_FORMAT fmt) noexcept;
    static bool IsNormalOnlyFormat(DXGI_FORMAT fmt) noexcept;
    static DXGI_FORMAT SanitizeSrvFormat(DXGI_FORMAT resFmt, DXGI_FORMAT srvFmt) noexcept;

    // Deterministic bound-SRV latching only (heuristic EvaluateAndLatchLocked removed).
    bool CreateFallbackDummyTextures(ID3D12Device* device) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device>   mDevice;
    Microsoft::WRL::ComPtr<ID3D12Resource> mDummyAlbedoTex; // 1x1 RGBA8 white
    Microsoft::WRL::ComPtr<ID3D12Resource> mDummyMersTex;   // 1x1 RGBA8 (M=0, E=0, R=0.85, S=0)
    Microsoft::WRL::ComPtr<ID3D12Resource> mDummyNormalTex; // 1x1 RGBA8 (0.5, 0.5, 1.0, 1.0)
    bool                                   mInitialized = false;

    mutable std::shared_mutex                           mTexMutex;
    std::unordered_map<ID3D12Resource*, TrackedTexInfo> mTrackedTextures;
    CapturedAtlasBindings                               mLatched{};
    uint64_t                                            mEventSeq = 1ull;
    std::atomic<uint64_t>                               mAtlasRevision{ 1ull };
    std::atomic<uint32_t>                               mTrackedCandidateCount{ 0u };
    std::atomic<bool>                                   mHasConfirmedAlbedo{ false };
    // 16-shard lock-striped CPU SRV descriptor -> SrvTexMeta cache (zero global lock contention on worker threads!)
    static constexpr size_t kSrvShards = 16u;
    struct alignas(64) SrvShard {
        mutable std::shared_mutex                  mutex;
        std::unordered_map<SIZE_T, SrvTexMeta>     map;
    };
    SrvShard                                            mSrvShards[kSrvShards];
    static size_t SrvShardIdx(SIZE_T ptr) noexcept { return (ptr >> 6u) & (kSrvShards - 1u); }

    mutable std::shared_mutex                           mUvMutex;
    std::unordered_map<uint32_t, BlockAtlasUvEntry>     mBlockFaceUvMap; // key = (blockId << 3) | faceDir
    std::atomic<const BedrockHostApiV2*>                mHostApiV2{ nullptr };
    uint32_t                                            mLastHostVisualEpoch = 0u;
    uint32_t                                            mDiagLogCount        = 0u;
};

} // namespace vibrantpt::terrain
