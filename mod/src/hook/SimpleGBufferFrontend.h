#pragma once

#include "camera/HaltonJitter.h"
#include "core/IGBufferFrontend.h"
#include "interop/BedrockHostApiV3.h"
#include "terrain/GpuDrivenTerrain.h"
#include "terrain/TerrainAtlasCapture.h"

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace vibrantpt::hook {

/// Captured Simple-mode Weather.material.bin draw for replay into mTransC6 (Pass 4).
struct CapturedWeatherDraw {
    ID3D12PipelineState*        companionPso = nullptr;
    ID3D12RootSignature*        rootSig      = nullptr;
    ID3D12DescriptorHeap*       heaps[2]{};
    uint32_t                    heapCount    = 0u;
    D3D12_GPU_VIRTUAL_ADDRESS   rootCbvs[16]{};
    D3D12_GPU_DESCRIPTOR_HANDLE rootTables[16]{};
    D3D12_VERTEX_BUFFER_VIEW    vbViews[8]{};
    uint8_t                     vbValidMask  = 0u;
    D3D12_INDEX_BUFFER_VIEW     ibView{};
    bool                        isIndexed    = true;
    uint32_t                    countPerInst = 0u;
    uint32_t                    instCount    = 1u;
    uint32_t                    startIdxOrV  = 0u;
    int32_t                     baseVertex   = 0;
    uint32_t                    startInst    = 0u;
};

/// Per-vertex payload matching ActorGbufVertex in terrain_render.hlsl (64 bytes).
struct alignas(4) ActorGbufVertexCpu {
    float    currPosRel[3]{};
    uint32_t packedAlbedo = 0xFFFFFFFFu;
    float    prevPosRel[3]{};
    uint32_t packedPbr    = 0x000000D9u; // rough=0.85, metal=0, emissive=0, sss=0
    float    worldNormal[3]{ 0.0f, 1.0f, 0.0f };
    uint32_t blockOrEntId = 0u;
    float    uv0[2]{ 0.0f, 0.0f };
    uint32_t drawMeta     = 1u;
    uint32_t pad0         = 0u;
};
static_assert(sizeof(ActorGbufVertexCpu) == 64u, "ActorGbufVertexCpu must match terrain_render.hlsl (64 B)");

/// Phase 5C — Clean Semantic IGBufferFrontend for Simple Mode (Zero Vibrant Visuals Overhead).
///
/// Combines:
///   - terrain::GpuDrivenTerrain (single-draw ExecuteIndirect Reverse-Z D32_FLOAT + Hi-Z culling)
///   - terrain::TerrainAtlasCapture (live decrypted atlas.terrain + MERS + Normal GPU SRVs)
///   - 5 clean semantic G-buffer MRTs (zero baked AO, explicit 16-bit block/material IDs,
///     octahedral normals, separate metalness/subsurface, unjittered camera + per-bone actor MVs)
///   - Native RGBA16F HDR output buffer (retiring R11G11B10_FLOAT forward-diff heuristics)
///   - BedrockHostApiV3 HOST_SKIP_NATIVE_TERRAIN coordination when active
class SimpleGBufferFrontend final : public core::IGBufferFrontend {
public:
    static SimpleGBufferFrontend& Instance() noexcept;

    SimpleGBufferFrontend(const SimpleGBufferFrontend&)            = delete;
    SimpleGBufferFrontend& operator=(const SimpleGBufferFrontend&) = delete;

    bool Initialize(ID3D12Device* device, uint32_t initialWidth = 0u, uint32_t initialHeight = 0u) noexcept;
    void Shutdown() noexcept;

    /// Ensures the 5 semantic MRTs, Reverse-Z D32_FLOAT, native RGBA16F HDR, and optional translucent c6/c7/depth targets match (w, h).
    bool EnsureRenderTargets(uint32_t width, uint32_t height, bool allocTranslucent = false) noexcept;

    /// Enables/disables Simple-mode GPU-driven terrain frontend and syncs HOST_SKIP_NATIVE_TERRAIN via HostApiV3.
    void SetEnabled(bool enabled, bool allowSkipNativeTerrain = true) noexcept;
    [[nodiscard]] bool IsEnabled() const noexcept { return mEnabled.load(std::memory_order_acquire); }
    [[nodiscard]] static bool IsEnvOptInEnabled() noexcept;

    /// Queues a subchunk mesh from StandaloneChunkStreamer into the persistent GPU quad arena.
    bool QueueSubchunkFromMesh(
        const dxr::SubchunkKey&      key,
        const dxr::SubchunkMeshData& mesh,
        uint64_t                     currentFenceValue
    ) noexcept;
    /// Track 1: Queues exact Mojang Tessellator-harvested quads (authoritative over legacy manual mesh).
    bool QueueHarvestedSubchunkQuads(
        const dxr::SubchunkKey&           key,
        std::vector<terrain::TerrainQuad> quads,
        float                             boundsMinY,
        float                             boundsMaxY,
        uint32_t                          subchunkFlags,
        uint64_t                          currentFenceValue
    ) noexcept;
    void RemoveSubchunk(const dxr::SubchunkKey& key, uint64_t retireFenceValue) noexcept;
    void OnWorldReset(uint64_t retireFenceValue) noexcept;
    void OnBeforeResize() noexcept;

    /// Replaces the current frame's GPU-skinned actor triangle vertices (per-bone curr/prev positions).
    void SetFrameActorVertices(const std::vector<ActorGbufVertexCpu>& verts) noexcept;

    /// Pass 4: Capture & replay Simple-mode Weather.material.bin draws into mTransC6 (c7.a == 0 -> CSTranslucent isRainOnly).
    void OnWeatherCmdListReset(ID3D12GraphicsCommandList* cmdList) noexcept;
    void CaptureWeatherDraw(ID3D12GraphicsCommandList* cmdList, const CapturedWeatherDraw& draw) noexcept;
    void ClearCapturedWeather() noexcept;

    /// Executes one full Simple-mode G-buffer frame:
    ///   1. Reclaim retired GPU quad ranges & flush staged subchunk uploads
    ///   2. Clear 5 semantic MRTs + Reverse-Z D32_FLOAT (0.0)
    ///   3. CSCullChunks + single-draw ExecuteIndirect terrain pass
    ///   4. Actor G-buffer raster pass (VSActorGBuffer / PSActorGBuffer) with per-bone MVs
    ///   5. Conservative min-depth Hi-Z mip pyramid build for next frame
    ///   6. Optional ~0.05 ms Reverse-Z D32F -> Mojang D24S8 depth blit for native entity/HUD occlusion
    bool ExecuteFrame(
        ID3D12GraphicsCommandList*          cmdList,
        const camera::CameraHistoryTracker& camera,
        const camera::JitterSample&         jitter,
        uint32_t                            frameIndex,
        uint32_t                            frameSlot,
        uint64_t                            completedFenceValue,
        uint64_t                            submitFenceValue,
        ID3D12Resource*                     mojangD24S8        = nullptr,
        D3D12_RESOURCE_STATES               mojangDepthState   = D3D12_RESOURCE_STATE_DEPTH_WRITE,
        uint32_t                            mojangDepthW       = 0u,
        uint32_t                            mojangDepthH       = 0u,
        bool                                mojangIsReverseZ   = false,
        ID3D12Resource*                     mojangColorTarget  = nullptr,
        DXGI_FORMAT                         mojangColorFmt     = DXGI_FORMAT_UNKNOWN,
        D3D12_RESOURCE_STATES               mojangColorState   = D3D12_RESOURCE_STATE_RENDER_TARGET,
        const float*                        sunDir3            = nullptr,
        const float*                        skyAmbient3        = nullptr,
        bool                                splitTranslucent   = false
    ) noexcept;

    [[nodiscard]] terrain::GpuDrivenTerrain& GpuTerrain() noexcept { return mGpuTerrain; }
    [[nodiscard]] ID3D12Resource* Colortex1Resource() const noexcept { return mColortex1.Get(); }
    [[nodiscard]] ID3D12Resource* Colortex2Resource() const noexcept { return mColortex2.Get(); }
    [[nodiscard]] ID3D12Resource* Colortex3Resource() const noexcept { return mColortex3.Get(); }
    [[nodiscard]] ID3D12Resource* Colortex4Resource() const noexcept { return mColortex4.Get(); }
    [[nodiscard]] ID3D12Resource* DepthD32fResource() const noexcept { return mDepthD32f.Get(); }
    [[nodiscard]] ID3D12Resource* SemanticMatResource() const noexcept { return mSemanticMat.Get(); }
    [[nodiscard]] ID3D12Resource* NativeHdrRgba16fResource() const noexcept { return mNativeHdrRgba16f.Get(); }
    [[nodiscard]] ID3D12Resource* TransC6Resource() const noexcept { return mTransC6.Get(); }
    [[nodiscard]] ID3D12Resource* TransC7Resource() const noexcept { return mTransC7.Get(); }
    [[nodiscard]] ID3D12Resource* TransDepthD32fResource() const noexcept { return mTransDepthD32f.Get(); }
    [[nodiscard]] bool            HasTranslucentTargets() const noexcept { return mTransC6 != nullptr && mTransC7 != nullptr && mTransDepthD32f != nullptr; }
    [[nodiscard]] bool            HasActorGbufPipeline() const noexcept { return mActorPso != nullptr && mActorTexSrvHeap != nullptr; }
    [[nodiscard]] uint32_t        Width() const noexcept { return mWidth; }
    [[nodiscard]] uint32_t        Height() const noexcept { return mHeight; }

    /// Transitions SimpleGBufferFrontend's 4 G-buffer MRTs + Reverse-Z D32F between
    /// RENDER_TARGET/DEPTH_WRITE and NON_PIXEL_SHADER_RESOURCE for RayQuery + DLSS-RR + FinalPost.
    void TransitionGbuffersForRayQuery(ID3D12GraphicsCommandList* cmdList, bool toSrv) noexcept;

    /// Exact 2x2 / 3x3 sub-pixel downsample from native-res unjittered Simple G-buffer (mColortex1..4 + mDepthD32f, SRV)
    /// into DLSS-RR internal-res targets (dstC1..dstC4 + dstDepth, UAV).
    [[nodiscard]] bool HasDownsamplePipeline() const noexcept { return mDownsamplePso != nullptr; }
    bool DispatchDownsampleToScaled(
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
    ) noexcept;

    /// Phase 5C: Hardware depth-tested composite of FinalPost's full-res LDR output + converted
    /// Reverse-Z terrain depth onto Mojang's Simple-mode SceneColor + SceneDepth (1x..8x MSAA).
    bool CompositeFinalLdrToSimple(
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
        bool                                entitiesAlreadyComposited = false
    ) noexcept;

    // ========================================================================
    // core::IGBufferFrontend
    // ========================================================================
    [[nodiscard]] const char* FrontendName() const noexcept override { return "VibrantPT-Simple-GpuTerrain"; }
    [[nodiscard]] bool IsInstalled() const noexcept override { return mInitialized.load(std::memory_order_acquire); }
    [[nodiscard]] ID3D12Device* Device() const noexcept override { return mDevice.Get(); }
    [[nodiscard]] const abi::VibrantPtFrameResources& FrameResources() const noexcept override { return mFrameRes; }
    [[nodiscard]] uint32_t FrameIndex() const noexcept override { return mFrameIndex.load(std::memory_order_relaxed); }

private:
    SimpleGBufferFrontend() = default;
    ~SimpleGBufferFrontend() override { Shutdown(); }

    static constexpr uint32_t kFrameSlots       = 4u;
    static constexpr uint32_t kMaxActorVertices = 131072u; // ~6 MB upload buffer per slot

    bool CreateActorPipeline(ID3D12Device* device) noexcept;
    bool CreateSimpleCompPipeline(ID3D12Device* device) noexcept;
    bool CreateDownsamplePipeline(ID3D12Device* device) noexcept;
    ID3D12PipelineState* GetOrCreateSimpleCompPso(DXGI_FORMAT rtvFmt, DXGI_FORMAT dsvFmt, uint32_t sampleCount, bool mojangIsReverseZ, bool isPtLdr = false) noexcept;
    bool EnsureRenderTargetsLocked(uint32_t width, uint32_t height, bool allocTranslucent = true) noexcept;
    void DeferReleaseRenderTargetsLocked() noexcept;
    void TickDeferredReleasesLocked() noexcept;
    void DestroyRenderTargets() noexcept;
    void SyncHostTerrainSkipFlag(bool skipNativeTerrain) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device>         mDevice;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtvHeap;   // 7 RTVs: colortex1..4, semanticMat, nativeHdr16f, scratch simpleColor
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mDsvHeap;   // 2 DSVs: [0]=Reverse-Z D32_FLOAT, [1]=scratch Mojang D24S8/D32F
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mActorSrvHeap; // 4 SRVs (1 per frame slot) + 4*3 SRVs for simpleColor composite
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mSimpleCompRootSig;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> mSimpleCompPsos;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mDownsampleRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mDownsamplePso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mDownsampleHeap; // kFrameSlots * 10 (5 SRV + 5 UAV)
    Microsoft::WRL::ComPtr<ID3D12Resource>       mDownsampleCbUpload[kFrameSlots];
    uint8_t*                                     mDownsampleCbMapped[kFrameSlots]{};

    // 5 Clean Semantic G-Buffer MRTs + Reverse-Z Depth + Native RGBA16F HDR
    Microsoft::WRL::ComPtr<ID3D12Resource> mColortex1;        // R8G8B8A8_UNORM (unpolluted albedo + matFlags)
    Microsoft::WRL::ComPtr<ID3D12Resource> mColortex2;        // R8G8B8A8_UNORM (F0 + roughness)
    Microsoft::WRL::ComPtr<ID3D12Resource> mColortex3;        // R16G16B16A16_FLOAT (world normal + band)
    Microsoft::WRL::ComPtr<ID3D12Resource> mColortex4;        // R16G16_FLOAT (exact unjittered motion vectors)
    Microsoft::WRL::ComPtr<ID3D12Resource> mSemanticMat;      // R16G16B16A16_UINT (blockId16, PBR, octNormal16)
    Microsoft::WRL::ComPtr<ID3D12Resource> mDepthD32f;        // R32_TYPELESS / D32_FLOAT Reverse-Z
    Microsoft::WRL::ComPtr<ID3D12Resource> mNativeHdrRgba16f; // R16G16B16A16_FLOAT HDR output
    Microsoft::WRL::ComPtr<ID3D12Resource> mTransC6;          // R8G8B8A8_UNORM translucent albedo + alpha
    Microsoft::WRL::ComPtr<ID3D12Resource> mTransC7;          // R16G16B16A16_FLOAT translucent normal + classId
    Microsoft::WRL::ComPtr<ID3D12Resource> mTransDepthD32f;    // R32_TYPELESS / D32_FLOAT Reverse-Z translucent depth
    Microsoft::WRL::ComPtr<ID3D12Resource> mWeatherDepthD24S8; // Lazy 1x R24G8_TYPELESS / D24_UNORM_S8_UINT depth for Weather.material.bin replay
    std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Resource>, uint32_t>> mDeferredRtReleases;
    std::mutex                                                                mWeatherMutex;
    std::unordered_map<ID3D12GraphicsCommandList*, std::vector<CapturedWeatherDraw>> mWeatherDrawsByList;

    // Actor G-Buffer PSO + per-slot upload vertex buffers + per-batch texture SRV heap
    static constexpr uint32_t kMaxActorTexBatches = 2048u;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mActorRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mActorPso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mActorTexSrvHeap; // kFrameSlots * kMaxActorTexBatches
    Microsoft::WRL::ComPtr<ID3D12Resource>       mActorDummyWhiteTex;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mActorDummyZeroTex; // 1x1 transparent RGBA8 for secondaryTex fallback
    Microsoft::WRL::ComPtr<ID3D12Resource>       mActorDummyFragCb;  // 512-byte zeroed CBV when live cb1 is absent
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mBoundActorTextures[kFrameSlots]; // Keep per-slot actor SRV textures alive across GPU in-flight frames
    Microsoft::WRL::ComPtr<ID3D12Resource>       mActorVbUpload[kFrameSlots];
    uint8_t*                                    mActorVbMapped[kFrameSlots]{};
    Microsoft::WRL::ComPtr<ID3D12Resource>      mActorCbUpload[kFrameSlots];
    uint8_t*                                    mActorCbMapped[kFrameSlots]{};

    terrain::GpuDrivenTerrain    mGpuTerrain;
    abi::VibrantPtFrameResources mFrameRes{};

    mutable std::mutex              mMutex;
    std::vector<ActorGbufVertexCpu> mPendingActorVerts;
    uint32_t                        mWidth          = 0u;
    uint32_t                        mHeight         = 0u;
    uint32_t                        mRtvInc         = 0u;
    uint32_t                        mDsvInc         = 0u;
    uint32_t                        mCbvSrvInc      = 0u;
    std::atomic<bool>               mInitialized{ false };
    std::atomic<bool>               mEnabled{ false };
    std::atomic<uint32_t>           mFrameIndex{ 0u };
};

} // namespace vibrantpt::hook
