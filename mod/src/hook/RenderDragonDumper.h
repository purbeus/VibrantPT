#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>

namespace vibrantpt::hook {

/// Lightweight, zero-idle-overhead 1-frame D3D12 RenderDragon / Vibrant Visuals pass dumper.
/// Armed via F8 -> "Dump 1:1 Frame Graph", %TEMP%\vibrantpt_trigger_rd_dump.txt,
/// or VIBRANTPT_RD_DUMP=1, flushing to %TEMP%\vibrantpt_rd_dump.log (and frame-stamped copy)
/// 4 frames after capture completion so readback requires zero GPU stalls.
class RenderDragonDumper {
public:
    static RenderDragonDumper& Instance() noexcept;

    void InitializeOnce() noexcept;
    void RequestDump() noexcept;
    void Shutdown() noexcept;

    [[nodiscard]] bool IsLegacyHookBypassed() const noexcept {
        return mDisableLegacyPathEnv || mArmedOrRecording.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsRecording() const noexcept {
        return mRecording.load(std::memory_order_acquire);
    }

    /// Called from HookPresent: arms next frame, stops recording at end of frame,
    /// and flushes log + deferred pixel/depth/stencil probes at captureEndFrame + 4.
    void OnPresent(
        ID3D12Device* device,
        uint32_t      frameIdx,
        uint32_t      swapW,
        uint32_t      swapH,
        DXGI_FORMAT   swapFmt
    ) noexcept;

    /// Always-on lightweight metadata tracking for Texture2D >= 320x180 & RTV/DSV/PSO descriptors.
    void TrackTexture2D(
        ID3D12Resource*            res,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES      initialState
    ) noexcept;
    void TrackRTV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res, DXGI_FORMAT viewFmt) noexcept;
    void TrackDSV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res, DXGI_FORMAT viewFmt) noexcept;
    void TrackGraphicsPso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, ID3D12PipelineState* pso) noexcept;
    void TrackComputePso(const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, ID3D12PipelineState* pso) noexcept;
    void TrackPipelineStateStream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, ID3D12PipelineState* pso) noexcept;

    /// Strictly gated by IsRecording() at call sites (zero idle overhead).
    void RecordSetPipelineState(ID3D12GraphicsCommandList* cmdList, ID3D12PipelineState* pso = nullptr) noexcept;
    void RecordDraw(ID3D12GraphicsCommandList* cmdList, bool skipped = false) noexcept;
    void RecordDispatch(ID3D12GraphicsCommandList* cmdList, UINT gx, UINT gy, UINT gz, bool skipped = false) noexcept;
    void RecordOMSetRenderTargets(
        ID3D12GraphicsCommandList*         cmdList,
        UINT                               numRTVs,
        const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
        BOOL                               singleRange,
        UINT                               rtvIncSize,
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv
    ) noexcept;
    void RecordResourceBarrier(
        ID3D12GraphicsCommandList*    cmdList,
        UINT                          numBarriers,
        const D3D12_RESOURCE_BARRIER* barriers
    ) noexcept;
    void OnExecuteCommandLists(
        ID3D12CommandQueue*       queue,
        UINT                      numCmdLists,
        ID3D12CommandList* const* cmdLists
    ) noexcept;

    /// Called AFTER original ResourceBarrier while IsRecording() is true (under ScopedInternalGuard).
    /// Issues 2x2 color probes (gbuf0/1/2, pre/post-forward deferredHdr) and full-subresource
    /// depth+S8 stencil probes (opaqueDepth, translucentDepth).
    void OnPostResourceBarrier(
        ID3D12GraphicsCommandList*    cmdList,
        UINT                          numBarriers,
        const D3D12_RESOURCE_BARRIER* barriers
    ) noexcept;

    static const char* DxgiFormatName(DXGI_FORMAT fmt) noexcept;

private:
    RenderDragonDumper() = default;

    struct TrackedTex {
        ID3D12Resource*       ptr          = nullptr;
        uint64_t              width        = 0;
        uint32_t              height       = 0;
        DXGI_FORMAT           format       = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_FLAGS  flags        = D3D12_RESOURCE_FLAG_NONE;
        uint16_t              mipLevels    = 1;
        uint16_t              arraySize    = 1;
        D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
        uint32_t              seqId        = 0;
    };

    struct ViewInfo {
        ID3D12Resource* res     = nullptr;
        DXGI_FORMAT     viewFmt = DXGI_FORMAT_UNKNOWN;
    };

    enum class EventKind : uint8_t {
        OmSetRt,
        Dispatch,
        BarrierTransition,
        BarrierUav,
        ExecCmdLists,
    };

    struct RtSlot {
        ID3D12Resource* res     = nullptr;
        DXGI_FORMAT     viewFmt = DXGI_FORMAT_UNKNOWN;
    };

    struct PassEvent {
        EventKind                  kind        = EventKind::OmSetRt;
        ID3D12GraphicsCommandList* cmdList     = nullptr;
        ID3D12CommandQueue*        queue       = nullptr;
        uint32_t                   psoSince    = 0;
        uint32_t                   gx = 0, gy = 0, gz = 0;
        uint32_t                   numRTVs     = 0;
        RtSlot                     rtvs[8]{};
        RtSlot                     dsv{};
        ID3D12Resource*            barrierRes  = nullptr;
        D3D12_RESOURCE_STATES      stateBefore = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES      stateAfter  = D3D12_RESOURCE_STATE_COMMON;
        std::vector<ID3D12CommandList*> execCmds;
    };

    struct ProbeSlot {
        uint32_t                   slotIdx   = 0;
        uint32_t                   passIdx   = 0;
        ID3D12Resource*            res       = nullptr;
        uint32_t                   seqId     = 0;
        DXGI_FORMAT                format    = DXGI_FORMAT_UNKNOWN;
        uint32_t                   width     = 0;
        uint32_t                   height    = 0;
        ID3D12GraphicsCommandList* cmdList   = nullptr;
        D3D12_RESOURCE_STATES      stBefore  = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES      stAfter   = D3D12_RESOURCE_STATE_COMMON;
        uint32_t                   ptX[3]{};
        uint32_t                   ptY[3]{};
    };

    struct DepthProbeSlot {
        uint32_t                               slotIdx          = 0;
        uint32_t                               passIdx          = 0;
        ID3D12Resource*                        res              = nullptr;
        uint32_t                               seqId            = 0;
        DXGI_FORMAT                            format           = DXGI_FORMAT_UNKNOWN;
        uint32_t                               width            = 0;
        uint32_t                               height           = 0;
        ID3D12GraphicsCommandList*             cmdList          = nullptr;
        D3D12_RESOURCE_STATES                  stBefore         = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES                  stAfter          = D3D12_RESOURCE_STATE_COMMON;
        bool                                   hasStencil       = false;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT     depthFootprint{};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT     stencilFootprint{};
        uint64_t                               totalBytes       = 0;
        uint32_t                               ptX[3]{};
        uint32_t                               ptY[3]{};
        Microsoft::WRL::ComPtr<ID3D12Resource> readbackBuf;
    };

    struct PsoMeta {
        bool                          isCompute       = false;
        uint32_t                      numRtvs         = 0u;
        DXGI_FORMAT                   rtvFormats[8]{};
        DXGI_FORMAT                   dsvFormat       = DXGI_FORMAT_UNKNOWN;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE topology        = D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
        bool                          hasBlend        = false;
        D3D12_BLEND_DESC              blend{};
        bool                          hasDepthStencil = false;
        D3D12_DEPTH_STENCIL_DESC      depthStencil{};
        bool                          hasRasterizer   = false;
        D3D12_RASTERIZER_DESC         rasterizer{};
        std::string                   vsDig;
        std::string                   psDig;
        std::string                   csDig;
    };

    struct PsoUse {
        ID3D12PipelineState* pso               = nullptr;
        uint32_t             draws             = 0u;
        uint32_t             skippedDraws      = 0u;
        uint32_t             dispatches        = 0u;
        uint32_t             skippedDispatches = 0u;
    };

    struct CmdSummary {
        uint32_t            draws             = 0u;
        uint32_t            skippedDraws      = 0u;
        uint32_t            dispatches        = 0u;
        uint32_t            skippedDispatches = 0u;
        std::vector<PsoUse> psoUses;
    };

    bool EnsureReadbackBuffer(ID3D12Device* device) noexcept;
    void FlushLog() noexcept;

    static constexpr uint64_t kReadbackBufBytes = 262144ull; // 64 slots * 3 pts * 1024 B = 192 KB
    static constexpr uint32_t kMaxProbeSlots    = 64u;
    static constexpr uint32_t kMaxDepthProbes   = 8u;

    std::atomic<bool> mInitialized{ false };
    std::atomic<bool> mRecording{ false };
    std::atomic<bool> mArmedOrRecording{ false };
    bool              mDisableLegacyPathEnv  = false;
    bool              mAutoDumpEnv           = false;
    bool              mAutoDumpFired         = false;
    bool              mEnableTriggerFilePoll = false;

    uint32_t      mPendingReadbackFrame = 0u;
    uint32_t      mCaptureFrameIdx      = 0u;
    uint32_t      mCaptureSwapW         = 0u;
    uint32_t      mCaptureSwapH         = 0u;
    DXGI_FORMAT   mCaptureSwapFmt       = DXGI_FORMAT_UNKNOWN;
    ID3D12Device* mDevice               = nullptr;

    Microsoft::WRL::ComPtr<ID3D12Resource> mReadbackBuf;

    mutable std::mutex                                                  mMutex;
    std::unordered_map<ID3D12Resource*, TrackedTex>                     mTextures;
    std::unordered_map<SIZE_T, ViewInfo>                                mRtvViews;
    std::unordered_map<SIZE_T, ViewInfo>                                mDsvViews;
    uint32_t                                                            mNextSeqId = 1u;

    std::unordered_map<ID3D12GraphicsCommandList*, uint32_t>            mPsoCounters;
    std::unordered_map<ID3D12Resource*, uint32_t>                       mProbeCountPerRes;
    std::unordered_map<ID3D12Resource*, uint32_t>                       mDepthProbeCountPerRes;
    std::vector<PassEvent>                                              mEvents;
    std::vector<ProbeSlot>                                              mProbes;
    std::vector<DepthProbeSlot>                                         mDepthProbes;
    std::unordered_set<ID3D12Resource*>                                 mReferencedInFrame;
    std::atomic<bool>                                                   mManualRequest{ false };
    std::unordered_map<ID3D12PipelineState*, PsoMeta>                   mPsoMeta;
    std::unordered_map<ID3D12GraphicsCommandList*, ID3D12PipelineState*> mCurPso;
    std::unordered_map<ID3D12GraphicsCommandList*, CmdSummary>          mCmdSummaries;
};

} // namespace vibrantpt::hook
