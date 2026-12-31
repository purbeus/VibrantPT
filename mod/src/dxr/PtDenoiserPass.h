#pragma once

#include "ContractABI.h"
#include "camera/HaltonJitter.h"

#include <cstdint>
#include <d3d12.h>
#include <vector>
#include <wrl/client.h>

namespace vibrantpt::dxr {

/// RR-free Demodulated Spatiotemporal SVGF Denoiser for GPUs without NVIDIA DLSS-RR
/// (Steam Deck / AMD RDNA 2-3 / Intel Arc). Allocates zero VRAM and performs zero work
/// when NVIDIA DLSS-RR is active.
class PtDenoiserPass {
public:
    PtDenoiserPass() = default;
    ~PtDenoiserPass() { ReleaseResources(); }

    PtDenoiserPass(const PtDenoiserPass&)            = delete;
    PtDenoiserPass& operator=(const PtDenoiserPass&) = delete;

    /// Runs Temporal Reprojection + 3-pass Edge-Stopping A-Trous on colortex0 in-place.
    /// Precondition & postcondition: colortex0..4, depthtex0, roughness are in NON_PIXEL_SHADER_RESOURCE.
    bool Dispatch(
        ID3D12GraphicsCommandList*          cmdList,
        ID3D12Device*                       device,
        const abi::VibrantPtFrameResources& frameRes,
        ID3D12Resource*                     roughnessRes,
        const camera::CameraHistoryTracker& cam,
        uint32_t                            frameIndex,
        bool                                resetHistory
    ) noexcept;

    void OnResize() noexcept;
    void ReleaseResources() noexcept;

private:
    bool EnsurePipelines(ID3D12Device* device) noexcept;
    bool EnsureTextures(ID3D12Device* device, uint32_t width, uint32_t height) noexcept;
    void TickDeferredReleases() noexcept;

    struct DeferredTex {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint32_t                               framesLeft = 4u;
    };

    static constexpr uint32_t kFrameSlots       = 4u;
    static constexpr uint32_t kPassesPerFrame   = 4u; // Temporal + 3 A-Trous
    static constexpr uint32_t kSrvsPerPass      = 9u;
    static constexpr uint32_t kUavsPerPass      = 4u;
    static constexpr uint32_t kDescsPerPass     = kSrvsPerPass + kUavsPerPass;
    static constexpr uint32_t kDescsPerSlot     = kPassesPerFrame * kDescsPerPass;

    ID3D12Device*                               mDevice = nullptr;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> mRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mTemporalPso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> mAtrousPso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mDescHeap;
    UINT                                        mDescInc = 0u;

    Microsoft::WRL::ComPtr<ID3D12Resource>      mHistIrrad[2];
    Microsoft::WRL::ComPtr<ID3D12Resource>      mHistMom[2];
    Microsoft::WRL::ComPtr<ID3D12Resource>      mHistGeo[2];
    Microsoft::WRL::ComPtr<ID3D12Resource>      mAtrousA;
    Microsoft::WRL::ComPtr<ID3D12Resource>      mAtrousB;

    std::vector<DeferredTex>                    mDeferred;
    uint32_t                                    mWidth        = 0u;
    uint32_t                                    mHeight       = 0u;
    uint32_t                                    mPingPong     = 0u;
    uint32_t                                    mSlotCursor   = 0u;
    bool                                        mForceReset   = true;
};

} // namespace vibrantpt::dxr
