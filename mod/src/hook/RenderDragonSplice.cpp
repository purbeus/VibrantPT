#include "hook/RenderDragonSplice.h"
#include "interop/InteropHost.h"
#include "dxr/AccelerationStructureManager.h"
#include "dxr/ActorGeometryCapture.h"
#include "style/StylePackManager.h"
#include "core/AsyncLogger.h"
#include "core/BiomeAtmosphere.h"
#include "core/CloudShapeStore.h"
#include "core/FrameSnapshot.h"
#include "core/FrameTelemetry.h"
#include "core/LogDir.h"
#include "core/SettingsStore.h"
#include "hook/RenderDragonDumper.h"
#include "hook/SimpleGBufferFrontend.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vibrantpt::hook {

void D3D12Runtime::ReleaseRdSpliceResources() noexcept {
    for (uint32_t i = 0u; i < kRdSpliceSlots; ++i) {
        mRdSpliceRing[i].listA0.Reset();
        mRdSpliceRing[i].listA.Reset();
        mRdSpliceRing[i].listB.Reset();
        mRdSpliceRing[i].listA2.Reset();
        mRdSpliceRing[i].listCPre.Reset();
        mRdSpliceRing[i].listC.Reset();
        mRdSpliceRing[i].allocA0.Reset();
        mRdSpliceRing[i].allocA.Reset();
        mRdSpliceRing[i].allocA2.Reset();
        mRdSpliceRing[i].allocB.Reset();
        mRdSpliceRing[i].allocCPre.Reset();
        mRdSpliceRing[i].allocC.Reset();
        mRdSpliceRing[i].fenceValue = 0ull;
    }
    mRdSpliceFence.Reset();
    if (mRdSpliceFenceEvent != nullptr) {
        CloseHandle(mRdSpliceFenceEvent);
        mRdSpliceFenceEvent = nullptr;
    }
    mRdSpliceFenceVal = 0ull;
    mRdSpliceCursor   = 0u;
    mRdOutputLdr.Reset();
    mRdC6.Reset();
    mRdC7.Reset();
    mRdOpaqueDepthCopy.Reset();
    mPreActorDepth.Reset();
    mActiveStyleFinalPostPso.Reset();
    mRetiredStylePsos.clear();
    mAppliedStyleShaderGen = 0ull;
    g_PtDenoiserPass.OnResize();
    mRdOutputW = 0u;
    mRdOutputH = 0u;
    mRdDepthFmt = DXGI_FORMAT_UNKNOWN;
}

bool D3D12Runtime::EnsureRdSpliceResources(uint32_t outW, uint32_t outH, DXGI_FORMAT depthFmt) noexcept {
    if (mDevice == nullptr || outW == 0u || outH == 0u) return false;
    if (depthFmt == DXGI_FORMAT_UNKNOWN) depthFmt = DXGI_FORMAT_R24G8_TYPELESS;

    if (!mRdSpliceFence) {
        if (FAILED(mDevice->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mRdSpliceFence)))) {
            return false;
        }
    }
    if (mRdSpliceFenceEvent == nullptr) {
        mRdSpliceFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (mRdSpliceFenceEvent == nullptr) return false;
    }

    for (uint32_t i = 0u; i < kRdSpliceSlots; ++i) {
        auto& s = mRdSpliceRing[i];
        if (!s.allocA0 && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocA0)))) {
            return false;
        }
        if (!s.allocA && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocA)))) {
            return false;
        }
        if (!s.allocA2 && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocA2)))) {
            return false;
        }
        if (!s.allocB && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocB)))) {
            return false;
        }
        if (!s.allocCPre && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocCPre)))) {
            return false;
        }
        if (!s.allocC && FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocC)))) {
            return false;
        }
        if (!s.listA0) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocA0.Get(), nullptr, IID_PPV_ARGS(&s.listA0)))) {
                return false;
            }
            s.listA0->SetName(L"VibrantPT_listA0");
            s.listA0->Close();
        }
        if (!s.listA) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocA.Get(), nullptr, IID_PPV_ARGS(&s.listA)))) {
                return false;
            }
            s.listA->SetName(L"VibrantPT_listA1");
            s.listA->Close();
        }
        if (!s.listA2) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocA2.Get(), nullptr, IID_PPV_ARGS(&s.listA2)))) {
                return false;
            }
            s.listA2->SetName(L"VibrantPT_listA2");
            s.listA2->Close();
        }
        if (!s.listB) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocB.Get(), nullptr, IID_PPV_ARGS(&s.listB)))) {
                return false;
            }
            s.listB->SetName(L"VibrantPT_listB");
            s.listB->Close();
        }
        if (!s.listCPre) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocCPre.Get(), nullptr, IID_PPV_ARGS(&s.listCPre)))) {
                return false;
            }
            s.listCPre->SetName(L"VibrantPT_listCPre");
            s.listCPre->Close();
        }
        if (!s.listC) {
            if (FAILED(mDevice->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocC.Get(), nullptr, IID_PPV_ARGS(&s.listC)))) {
                return false;
            }
            s.listC->SetName(L"VibrantPT_listC");
            s.listC->Close();
        }
    }

    static uint32_t sLastCommittedSpliceW = 0u;
    static uint32_t sLastCommittedSpliceH = 0u;
    if (!mRdOutputLdr || !mRdC6 || !mRdC7 || !mRdOpaqueDepthCopy || !mPreActorDepth ||
        mRdOutputW != outW || mRdOutputH != outH || mRdDepthFmt != depthFmt) {
        const bool anyExisting = (mRdOutputLdr != nullptr || mRdC6 != nullptr || mRdC7 != nullptr ||
                                  mRdOpaqueDepthCopy != nullptr || mPreActorDepth != nullptr);
        const bool prevMismatch = (mRdOutputW != 0u && (mRdOutputW != outW || mRdOutputH != outH)) || (sLastCommittedSpliceW != 0u && (sLastCommittedSpliceW != outW || sLastCommittedSpliceH != outH));
        if (prevMismatch || anyExisting) {
            FlushCommandQueueIdle(mDevice, mCommandQueue);
        }
        if (prevMismatch) {
            interop::InteropHost::Instance().NotifyBeforeResize();
            dxr::ActorGeometryCapture::Instance().ResetAllCaptures();
            g_FinalPostPass.DeferReleaseSizedResources();
            if (mStateTracker != nullptr) {
                mStateTracker->DeferReleaseScaledResources();
                mStateTracker->DeferReleaseResources();
                for (uint32_t ti = 0u; ti < 4u; ++ti) mStateTracker->TickDeferredReleases();
                mStateTracker->RequestVolumetricReset();
            }
            if (mStreamline != nullptr) {
                mStreamline->FreeViewportResources();
            }
            {
                std::lock_guard<std::mutex> lock(mMutex);
                // w70: Preserve the newest same-frame camera across EnsureRdSpliceResources so frame 0
                // after an MRT resize immediately uses the new post-resize aspect & projection!
                while (g_PendingCamQueue.size() > 1u) {
                    g_PendingCamQueue.pop_front();
                }
                g_HasLatchedGbufferCamera = false;
                g_RdNeedsCamDrain.store(true, std::memory_order_release);
                mResetDlssHistory         = true;
                mPendingResizeResetFrames = 6u;
                mResizeDiagLogFrames      = 10u;
                mResizeSkipLogFrames      = 30u;
                SetResizeResetFramesRemaining(6u);
                mCamera.InvalidateHistory();
                mSimplePtCam.InvalidateHistory();
            }
            {
                char rdbuf[192]{};
                std::snprintf(rdbuf, sizeof(rdbuf), "[RESIZE_DIAG] MRT resize %ux%u -> %ux%u (reset=6)",
                    mRdOutputW, mRdOutputH, outW, outH);
                WriteCalibrationLine(rdbuf);
            }
        }
        mRdOutputLdr.Reset();
        mRdC6.Reset();
        mRdC7.Reset();
        mRdOpaqueDepthCopy.Reset();
    mPreActorDepth.Reset();
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width            = outW;
        desc.Height           = outH;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels        = 1u;
        desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mRdOutputLdr)))) {
            return false;
        }
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mRdC6)))) {
            return false;
        }
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mRdC7)))) {
            return false;
        }
        desc.Format = depthFmt;
        desc.Flags  = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mRdOpaqueDepthCopy)))) {
            return false;
        }
        if (FAILED(mDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&mPreActorDepth)))) {
            return false;
        }
        mRdOutputW = outW; mRdOutputH = outH; mRdDepthFmt = depthFmt;
        sLastCommittedSpliceW = outW; sLastCommittedSpliceH = outH;
    }
    return true;
}

bool D3D12Runtime::RecordRdSpliceLists(
    ID3D12GraphicsCommandList4*     listA0,
    ID3D12GraphicsCommandList4*     listA1,
    ID3D12GraphicsCommandList4*     listA2,
    ID3D12GraphicsCommandList4*     listCPre,
    ID3D12GraphicsCommandList4*     listC,
    ID3D12GraphicsCommandList4*     listB,
    const RenderDragonFrameTargets& targets,
    bool                            hasPreActorCopy,
    bool                            hasPreClearStencilCopy,
    bool                            hasTranslucentSplice,
    bool                            hasForwardSplice,
    ID3D12CommandList* const*       submittedLists,
    uint32_t                        actorStartIdx,
    uint32_t                        opaqueDoneIdx
) {
    if ((hasPreClearStencilCopy && listA0 == nullptr) ||
        listA1 == nullptr || (hasTranslucentSplice && (listA2 == nullptr || !targets.translucentSeenThisFrame)) ||
        (hasForwardSplice && (listCPre == nullptr || listC == nullptr || targets.deferredHdr == nullptr || !targets.deferredHdrSeenThisFrame)) ||
        listB == nullptr ||
        mDevice == nullptr || mStateTracker == nullptr || mStreamline == nullptr ||
        !targets.HasOpaqueGBuffer() || targets.preHudLdr == nullptr || !targets.preHudSeenThisFrame) {
        return false;
    }
    // w65: Hard round-trip resize guard — verify all locked targets match targets.width x targets.height
    // before issuing any CopyResource or SRV reads (skips 1-frame mid-resize handover cleanly).
    {
        auto dimOk = [&](ID3D12Resource* r) noexcept -> bool {
            if (r == nullptr) return false;
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            return d.Width == targets.width && d.Height == targets.height;
        };
        if (!dimOk(targets.opaqueDepth) || !dimOk(targets.gbuf0Uint16) ||
            !dimOk(targets.gbuf1Unorm8) || !dimOk(targets.gbuf2Fp16) ||
            !dimOk(targets.preHudLdr) ||
            (hasTranslucentSplice && !dimOk(targets.translucentDepth)) ||
            (hasForwardSplice && !dimOk(targets.deferredHdr)) ||
            (hasPreClearStencilCopy && !dimOk(mPreActorDepth.Get()))) {
            if (mResizeSkipLogFrames > 0u) {
                char dmb[224]{};
                std::snprintf(dmb, sizeof(dmb), "[RESIZE_SKIP] reason=dimMismatch targets=%ux%u preHud=%p hdr=%p trans=%d fwd=%d",
                    targets.width, targets.height, static_cast<void*>(targets.preHudLdr),
                    static_cast<void*>(targets.deferredHdr), hasTranslucentSplice ? 1 : 0, hasForwardSplice ? 1 : 0);
                WriteCalibrationLine(dmb);
            }
            return false;
        }
    }
    if (hasPreClearStencilCopy && listA0 != nullptr && mPreActorDepth != nullptr) {
        D3D12_RESOURCE_BARRIER preCopy[2]{};
        preCopy[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preCopy[0].Transition.pResource   = targets.opaqueDepth;
        preCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        preCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        preCopy[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        preCopy[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preCopy[1].Transition.pResource   = mPreActorDepth.Get();
        preCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        preCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        preCopy[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        listA0->ResourceBarrier(2u, preCopy);
        listA0->CopyResource(mPreActorDepth.Get(), targets.opaqueDepth);
        std::swap(preCopy[0].Transition.StateBefore, preCopy[0].Transition.StateAfter);
        std::swap(preCopy[1].Transition.StateBefore, preCopy[1].Transition.StateAfter);
        listA0->ResourceBarrier(2u, preCopy);
        if (FAILED(listA0->Close())) {
            WriteCalibrationLine("[RD_SPLICE_ERR] listA0->Close() failed");
            return false;
        }
    }
    ID3D12GraphicsCommandList4* mainList = hasTranslucentSplice ? listA2 : listA1;
    g_FinalPostPass.ClearPreBlitSnapFlag();
    LARGE_INTEGER rdCpuStart{};
    QueryPerformanceCounter(&rdCpuStart);
    double rdPreDxrMs = 0.0;

    camera::CameraHistoryTracker camSnap{};
    ID3D12Resource*              tlas      = nullptr;
    camera::JitterSample         jitter{};
    uint32_t                     frameIdx          = 0u;
    bool                         resetHist         = false;
    uint32_t                     resizeResetFrames = 0u;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!g_PendingCamQueue.empty()) {
            // w39h/w68: True FIFO (front/pop_front) in steady state so GPU G-buffer frame N matches CPU camera N
            // (zero shadow detachment/pan flicker), with automatic drain on startup, resize, or skipped frames.
            const size_t qBefore = g_PendingCamQueue.size();
            const bool frameGap  = (g_RdLastSpliceFrame != 0u) &&
                                   (mFrameIndex < g_RdLastSpliceFrame || (mFrameIndex - g_RdLastSpliceFrame) > 2u);
            PendingCameraFrame f{};
            const bool didDrain = g_RdNeedsCamDrain.exchange(false, std::memory_order_acq_rel) ||
                                  frameGap || mPendingResizeResetFrames > 0u || qBefore >= 3u;
            if (didDrain) {
                f = g_PendingCamQueue.back();
                g_PendingCamQueue.clear();
            } else {
                // Steady-state 0-lag FIFO (qBefore == 1 or 2)
                f = g_PendingCamQueue.front();
                g_PendingCamQueue.pop_front();
            }
            g_RdLastSpliceFrame = mFrameIndex;
            mCamera.SetCurrentCamera(
                f.view, f.proj, f.pos, f.nearP, f.farP, f.fov, f.aspect, f.depthInverted
            );
            const float mrtAspect = (targets.height > 0u)
                ? (static_cast<float>(targets.width) / static_cast<float>(targets.height))
                : f.aspect;
            if (std::fabs(f.aspect - mrtAspect) > 0.08f) {
                // w70: Suppress stale pre-resize camera history if MRT & camera aspect still differ by 1 frame.
                mCamera.InvalidateHistory();
                mResetDlssHistory = true;
                if (mPendingResizeResetFrames < 4u) {
                    mPendingResizeResetFrames = 4u;
                }
                SetResizeResetFramesRemaining(mPendingResizeResetFrames);
            }
            if (mResizeDiagLogFrames > 0u) {
                --mResizeDiagLogFrames;
                const float fx = -f.view[2], fy = -f.view[6], fz = -f.view[10];
                char rdbuf[280]{};
                std::snprintf(rdbuf, sizeof(rdbuf),
                    "[RESIZE_DIAG] splice frame=%u qBefore=%zu drain=%d resetLeft=%u hasPrev=%d aspect=%.4f fov=%.3f mrt=%ux%u fwd=(%.3f,%.3f,%.3f) pos=(%.2f,%.2f,%.2f)",
                    mFrameIndex, qBefore, didDrain ? 1 : 0, mPendingResizeResetFrames,
                    mCamera.HasPrevFrame() ? 1 : 0, f.aspect, f.fov, targets.width, targets.height,
                    fx, fy, fz, f.pos[0], f.pos[1], f.pos[2]);
                WriteCalibrationLine(rdbuf);
            }
            static float sLastPopFwd[3]{ 0.0f, 0.0f, 0.0f };
            static uint32_t sRdRotPopLogs = 0u;
            const float fx = -f.view[2], fy = -f.view[6], fz = -f.view[10];
            const float df = std::fabs(fx - sLastPopFwd[0]) + std::fabs(fy - sLastPopFwd[1]) + std::fabs(fz - sLastPopFwd[2]);
            if (sRdRotPopLogs < 12u && (df > 0.015f || sRdRotPopLogs < 3u)) {
                ++sRdRotPopLogs;
                sLastPopFwd[0] = fx; sLastPopFwd[1] = fy; sLastPopFwd[2] = fz;
                char pbuf[240]{};
                std::snprintf(pbuf, sizeof(pbuf), "[RD_CAM_POP] tid=%lu qBefore=%zu fwd=(%.3f,%.3f,%.3f) pos=(%.2f,%.2f,%.2f)",
                    static_cast<unsigned long>(GetCurrentThreadId()), qBefore, fx, fy, fz, f.pos[0], f.pos[1], f.pos[2]);
                WriteCalibrationLine(pbuf);
            }
        }
        camSnap           = mCamera;
        tlas              = mTlasResource;
        jitter            = mCurrJitter;
        frameIdx          = mFrameIndex;
        resizeResetFrames = mPendingResizeResetFrames;
        resetHist         = mResetDlssHistory || (mPendingResizeResetFrames > 0u);
    }

    uint32_t scaledW = targets.width;
    uint32_t scaledH = targets.height;
    const auto ltSpl = GetLiveTuning();
    const sl::DLSSMode activeMode = mStreamline->QualityMode();
    const bool useSrUpscaler = mStreamline->UseSrMode();
    const bool upscalerSupported = mStreamline->IsActiveUpscalerSupported();
    const bool wantUpscaler = (useSrUpscaler ? ltSpl.enableRtDlssSr : ltSpl.enableDlssRr) && (activeMode != sl::DLSSMode::eOff);
    if (wantUpscaler && upscalerSupported && activeMode != sl::DLSSMode::eDLAA) {
        uint32_t qW = targets.width, qH = targets.height;
        mStreamline->QueryOptimalSettings(targets.width, targets.height, qW, qH);
        scaledW = std::clamp(qW & ~1u, 16u, targets.width);
        scaledH = std::clamp(qH & ~1u, 16u, targets.height);
    }
    const bool srOff = !wantUpscaler || !upscalerSupported;

    if (!mStateTracker->EnsureScaledResources(mDevice, scaledW, scaledH) ||
        !mStateTracker->EnsureAuxiliaryResources(mDevice, scaledW, scaledH) ||
        !g_RdUnpackPass.Initialize(mDevice)) {
        WriteCalibrationLine("[RD_SPLICE_ERR] EnsureScaledResources/EnsureAuxiliaryResources/g_RdUnpackPass.Initialize failed");
        return false;
    }

    auto& tel = core::FrameTelemetry::Instance();
    const bool doTel = tel.EnsureResources(mDevice, mCommandQueue);
    const uint32_t telSlot = doTel ? tel.BeginSpliceSlot(frameIdx, hasForwardSplice) : 0u;
    const core::FrameSnapshot& latchedSnap = core::FrameSnapshotBus::Instance().LatchForSplice();
    (void)latchedSnap;

    if (doTel) tel.WriteTimestamp(listA1, telSlot, core::FrameTelemetry::kQ_A1Start);

    auto runActorBlasBuild = [&](ID3D12GraphicsCommandList4* targetList) noexcept {
        auto& actorCap = dxr::ActorGeometryCapture::Instance();
        if (resizeResetFrames >= 5u) {
            actorCap.ResetAllCaptures();
            dxr::AccelerationStructureManager::SetActiveGpuActorBlas(0ull, 0u);
            tel.RecordSceneCounts(mActiveTlasInstances, mActiveEmissiveCount, 0u, 0u);
            return;
        }
        actorCap.Initialize(mDevice);
        const auto actorRes = actorCap.DispatchAndBuildBlas(
            targetList, submittedLists, actorStartIdx, opaqueDoneIdx, latchedSnap.cameraPos, frameIdx
        );
        dxr::AccelerationStructureManager::SetActiveGpuActorBlas(actorRes.blasVa, actorRes.triCount);
        tel.RecordSceneCounts(mActiveTlasInstances, mActiveEmissiveCount, actorRes.drawCount, actorRes.triCount);
        static uint32_t sActorCapLogCount = 0u;
        if (actorRes.drawCount > 0u && sActorCapLogCount < 5u && mServices.logInfo != nullptr) {
            ++sActorCapLogCount;
            char abuf[192]{};
            std::snprintf(abuf, sizeof(abuf), "[ACTOR_CAP] active cmdLists=%u draws=%u tris=%u preActorMask=%d hasTrans=%d",
                actorRes.cmdListCount, actorRes.drawCount, actorRes.triCount, hasPreActorCopy ? 1 : 0, hasTranslucentSplice ? 1 : 0);
            mServices.logInfo(abuf);
        } else if (frameIdx == 120u && actorRes.drawCount == 0u && mServices.logInfo != nullptr) {
            char abuf[160]{};
            std::snprintf(abuf, sizeof(abuf), "[ACTOR_CAP] frame=120 draws=0 tris=0 preActorMask=%d hasTrans=%d",
                hasPreActorCopy ? 1 : 0, hasTranslucentSplice ? 1 : 0);
            mServices.logInfo(abuf);
        }
    };

    // 1. Pre-DXR Actor BLAS + Chunk TLAS build (when 2-point splice in waterless End/Nether: runs on listA1; when 3-point: runs on listA2)
    if (!hasTranslucentSplice) {
        runActorBlasBuild(listA1);
        if (mPreDxrCb) {
            LARGE_INTEGER p0{}, p1{}; QueryPerformanceCounter(&p0);
            mPreDxrCb(listA1, camSnap);
            QueryPerformanceCounter(&p1);
            if (mQpcFreq.QuadPart > 0) rdPreDxrMs = (static_cast<double>(p1.QuadPart - p0.QuadPart) * 1000.0) / static_cast<double>(mQpcFreq.QuadPart);
            std::lock_guard<std::mutex> lock(mMutex);
            tlas = mTlasResource;
        }
        if (tlas != nullptr) {
            D3D12_RESOURCE_BARRIER tlasUav{};
            tlasUav.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            tlasUav.UAV.pResource = tlas;
            listA1->ResourceBarrier(1u, &tlasUav);
        }
    }

    // 2. Unpack Mojang's 3 RenderDragon MRTs + opaqueDepth into ScaledColor1..4 + ScaledDepth
    if (mRdOpaqueDepthCopy) {
        // v1.3 W3b: Waterless End/Nether also snapshot opaqueDepth for native-4K analytical sky bypass and DXR glass/grates.
        D3D12_RESOURCE_BARRIER copyOpq[2]{};
        copyOpq[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        copyOpq[0].Transition.pResource   = targets.opaqueDepth;
        copyOpq[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        copyOpq[0].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        copyOpq[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listA1->ResourceBarrier(1u, copyOpq);
        listA1->CopyResource(mRdOpaqueDepthCopy.Get(), targets.opaqueDepth);
        copyOpq[1]                         = copyOpq[0];
        copyOpq[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        copyOpq[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        listA1->ResourceBarrier(1u, &copyOpq[1]);
    }
    mStateTracker->TransitionPreRenderDragonUnpack(listA1, targets.opaqueDepth, hasTranslucentSplice ? nullptr : tlas);

    const auto liveTuning = GetLiveTuning();
    std::vector<abi::EntityMotionBox> entSnap;
    if (liveTuning.entityMotionVectors) {
        std::lock_guard<std::mutex> elk(g_EntityMotionMutex);
        entSnap = g_EntityMotionBoxes;
        D3D12Runtime::NotifyEntityMotionConsumed();
    }
    uint32_t subOx = 0u, subOy = 0u;
    bool useExactSubPx = false;
    if (core::SettingsStore::Instance().Snapshot().subpixelUnpackJitter &&
        !srOff && mStreamline->IsActiveUpscalerSupported() && !resetHist &&
        scaledW > 0u && scaledH > 0u && scaledW < targets.width && scaledH < targets.height) {
        if (targets.width == scaledW * 3u && targets.height == scaledH * 3u) {
            static constexpr uint32_t kSub3[9][2] = {
                {1u,1u}, {0u,0u}, {2u,2u}, {0u,2u}, {2u,0u}, {1u,0u}, {2u,1u}, {0u,1u}, {1u,2u}
            };
            const uint32_t sIdx = frameIdx % 9u;
            subOx = kSub3[sIdx][0]; subOy = kSub3[sIdx][1];
            jitter.xPx = 0.5f - (static_cast<float>(subOx) + 0.5f) / 3.0f;
            jitter.yPx = 0.5f - (static_cast<float>(subOy) + 0.5f) / 3.0f;
            useExactSubPx = true;
        } else if (targets.width == scaledW * 2u && targets.height == scaledH * 2u) {
            static constexpr uint32_t kSub2[4][2] = { {0u,0u}, {1u,1u}, {1u,0u}, {0u,1u} };
            const uint32_t sIdx = frameIdx % 4u;
            subOx = kSub2[sIdx][0]; subOy = kSub2[sIdx][1];
            jitter.xPx = 0.5f - (static_cast<float>(subOx) + 0.5f) / 2.0f;
            jitter.yPx = 0.5f - (static_cast<float>(subOy) + 0.5f) / 2.0f;
            useExactSubPx = true;
        }
    }
    g_RdUnpackPass.Dispatch(
        listA1,
        targets.gbuf1Unorm8,
        targets.gbuf0Uint16,
        targets.gbuf2Fp16,
        targets.opaqueDepth,
        *mStateTracker,
        camSnap,
        entSnap.empty() ? nullptr : entSnap.data(),
        static_cast<uint32_t>(entSnap.size()),
        liveTuning.entityMotionVectors,
        targets.width, targets.height,
        scaledW, scaledH,
        (hasPreActorCopy && mPreActorDepth != nullptr) ? mPreActorDepth.Get() : nullptr,
        useExactSubPx, subOx, subOy,
        (hasPreClearStencilCopy && mPreActorDepth != nullptr) ? mPreActorDepth.Get() : nullptr
    );

    mStateTracker->TransitionPostRenderDragonUnpack(listA1, targets.opaqueDepth);
    if (doTel) {
        tel.WriteTimestamp(listA1, telSlot, core::FrameTelemetry::kQ_A1End);
        tel.ResolveSlice(listA1, telSlot, core::FrameTelemetry::kQ_A1Start, 2u);
    }

    if (hasTranslucentSplice) {
        if (FAILED(listA1->Close())) {
            WriteCalibrationLine("[RD_SPLICE_ERR] listA1->Close() failed");
            return false;
        }

        // On listA2 (at translucentIdx): actor_skin (2->3), TLAS (3->4), trans_unpack (4->5), B0..C2 (5->14)
        if (doTel) {
            tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_A2Start);
        }
        runActorBlasBuild(mainList);
        if (doTel) {
            tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_PostActorSkin);
        }
        if (mPreDxrCb) {
            LARGE_INTEGER p0{}, p1{}; QueryPerformanceCounter(&p0);
            mPreDxrCb(mainList, camSnap);
            QueryPerformanceCounter(&p1);
            if (mQpcFreq.QuadPart > 0) rdPreDxrMs = (static_cast<double>(p1.QuadPart - p0.QuadPart) * 1000.0) / static_cast<double>(mQpcFreq.QuadPart);
            std::lock_guard<std::mutex> lock(mMutex);
            tlas = mTlasResource;
        }
        if (tlas != nullptr) {
            D3D12_RESOURCE_BARRIER tlasUav{};
            tlasUav.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            tlasUav.UAV.pResource = tlas;
            mainList->ResourceBarrier(1u, &tlasUav);
        }
        if (doTel) tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_PostTlas);

    }
    if (mRdOpaqueDepthCopy && mRdC6 && mRdC7) {
        D3D12_RESOURCE_BARRIER preTrans{};
        preTrans.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preTrans.Transition.pResource   = mRdOpaqueDepthCopy.Get();
        preTrans.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        preTrans.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        preTrans.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        mainList->ResourceBarrier(1u, &preTrans);

        ID3D12Resource* transDepthSrv = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
        g_RdUnpackPass.DispatchTranslucent(
            mainList, targets.gbuf1Unorm8, targets.gbuf0Uint16, targets.gbuf2Fp16,
            transDepthSrv, mRdOpaqueDepthCopy.Get(), mRdC6.Get(), mRdC7.Get(), camSnap, targets.width, targets.height
        );

        D3D12_RESOURCE_BARRIER postTrans[2]{};
        postTrans[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; postTrans[0].Transition.pResource = mRdC6.Get(); postTrans[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; postTrans[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; postTrans[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        postTrans[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; postTrans[1].Transition.pResource = mRdC7.Get(); postTrans[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; postTrans[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; postTrans[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        mainList->ResourceBarrier(2u, postTrans);
    }
    if (doTel) tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_PostTransUnp);

    // 3. Stage B: RayQuery cs_6_5 compute pass
    abi::VibrantPtFrameResources execRes{};
    execRes.colortex0    = mStateTracker->ScaledColor0();
    execRes.colortex1    = mStateTracker->ScaledColor1();
    execRes.colortex2    = mStateTracker->ScaledColor2();
    execRes.colortex3    = mStateTracker->ScaledColor3();
    execRes.colortex4    = mStateTracker->ScaledColor4();
    execRes.depthtex0    = mStateTracker->ScaledDepth();
    execRes.renderWidth  = scaledW;
    execRes.renderHeight = scaledH;
    execRes.outputWidth  = targets.width;
    execRes.outputHeight = targets.height;

    ID3D12Resource* hdrTarget = g_FinalPostPass.PrepareHdrTarget(mDevice, targets.width, targets.height);
    if (hdrTarget == nullptr) {
        WriteCalibrationLine("[RD_SPLICE_ERR] PrepareHdrTarget returned null");
        return false;
    }
    execRes.colortex5 = hdrTarget;

    RenderDragonFrontend::Instance().SetCurrentFrameHasForwardSplice(hasForwardSplice);
    if (mRayQueryCb) {
        const uint32_t rqTsBase = telSlot * core::FrameTelemetry::kQueriesPerSlot + 3u;
        mRayQueryCb(
            mainList, execRes, *mStateTracker, camSnap, jitter, frameIdx,
            doTel ? tel.QueryHeap() : nullptr, rqTsBase
        );
        if (doTel) tel.MarkQueryRangeWritten(telSlot, core::FrameTelemetry::kQ_PostB0, 7u);
    }

    // 4. Stage C: RR-free Demodulated SVGF (bypassed when DLSS-RR active) -> DLSS-RR / FSR / XeSS
    mStateTracker->TransitionRenderDragonPreDLSSRR(mainList);
    if (core::SettingsStore::Instance().Snapshot().lightingPipeline == 0 &&
        (mStreamline == nullptr || !mStreamline->IsDLSSRRSupported())) {
        g_PtDenoiserPass.Dispatch(
            mainList, mDevice, execRes, mStateTracker->RoughnessResource(),
            camSnap, frameIdx, resetHist
        );
    }
    const bool dlssOk = srOff ? false : mStreamline->Evaluate(
        mainList,
        execRes,
        mStateTracker->RoughnessResource(),
        mStateTracker->SpecHitDistResource(),
        mStateTracker->SpecAlbedoResource(),
        camSnap,
        jitter,
        frameIdx,
        resetHist
    );
    if (!dlssOk && scaledW == targets.width && scaledH == targets.height) {
        D3D12_RESOURCE_BARRIER toCopy[2]{};
        toCopy[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[0].Transition.pResource   = execRes.colortex0;
        toCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        toCopy[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCopy[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[1].Transition.pResource   = hdrTarget;
        toCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopy[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        mainList->ResourceBarrier(2u, toCopy);
        mainList->CopyResource(hdrTarget, execRes.colortex0);
        std::swap(toCopy[0].Transition.StateBefore, toCopy[0].Transition.StateAfter);
        std::swap(toCopy[1].Transition.StateBefore, toCopy[1].Transition.StateAfter);
        mainList->ResourceBarrier(2u, toCopy);
    }
    if (doTel) tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_PostDlss);

    // 4.5. Stage C2: Translucent Water / Glass / Portal composite onto hdrTarget
    if (mRdOpaqueDepthCopy && mRdC6 && mRdC7) {
        D3D12_RESOURCE_BARRIER uavHdr{};
        uavHdr.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavHdr.UAV.pResource = hdrTarget;
        if (mTranslucentCb) {
            mainList->ResourceBarrier(1u, &uavHdr);
            abi::VibrantPtFrameResources transRes = execRes;
            transRes.colortex6 = mRdC6.Get();
            transRes.colortex7 = mRdC7.Get();
            transRes.depthtex0 = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
            mTranslucentCb(mainList, transRes, mRdOpaqueDepthCopy.Get());
            mainList->ResourceBarrier(1u, &uavHdr);
        }

        // Keep mRdC6 and mRdC7 in NON_PIXEL_SHADER_RESOURCE through CSGlassComposite and FinalPost
        // (eliminates the UAV-vs-SRV state hazard on mRdC7 in CSGlassComposite); restore to UAV once after FinalPost!
        D3D12_RESOURCE_BARRIER restoreOpq{};
        restoreOpq.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restoreOpq.Transition.pResource   = mRdOpaqueDepthCopy.Get();
        restoreOpq.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restoreOpq.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        restoreOpq.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        mainList->ResourceBarrier(1u, &restoreOpq);
    }
    if (doTel) {
        tel.WriteTimestamp(mainList, telSlot, core::FrameTelemetry::kQ_PostC2);
        tel.ResolveSlice(mainList, telSlot, core::FrameTelemetry::kQ_A2Start, 13u);
    }

    // w39f: When RenderChunkForwardPBR is active on deferredHdr, defer Stage D FinalPost until
    // listC (after fwdEndIdx) and blit mHdrTarget -> deferredHdr in listCPre (before fwdBegIdx).
    const bool finalPostReady = g_FinalPostPass.Initialize(mDevice);
    // w61: Live Tier 2 Style Pack PSO hot-swap with 4-frame deferred release
    if (finalPostReady) {
        for (auto it = mRetiredStylePsos.begin(); it != mRetiredStylePsos.end(); ) {
            if (it->second <= 1u) it = mRetiredStylePsos.erase(it);
            else { --it->second; ++it; }
        }
        auto& spm = style::StylePackManager::Instance();
        const uint64_t curGen = spm.ShaderGeneration();
        if (curGen != mAppliedStyleShaderGen) {
            mAppliedStyleShaderGen = curGen;
            if (mActiveStyleFinalPostPso) {
                mRetiredStylePsos.emplace_back(std::move(mActiveStyleFinalPostPso), 4u);
            }
            const auto bc = spm.GetShaderBytecode(style::StyleShaderSlot::FinalPost);
            if (!bc.empty() && g_FinalPostPass.RootSignature() != nullptr) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = g_FinalPostPass.RootSignature();
                pd.CS             = { bc.data(), bc.size() };
                if (FAILED(mDevice->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mActiveStyleFinalPostPso)))) {
                    mActiveStyleFinalPostPso.Reset();
                    spm.SetSlotError("FinalPost custom PSO failed CreateComputePipelineState (root signature mismatch); reverted to core.");
                }
            }
            g_FinalPostPass.SetStyleOverridePso(mActiveStyleFinalPostPso.Get());
        }
    }
    abi::VibrantPtFrameResources postRes = execRes;
    postRes.colortex5 = mRdOutputLdr.Get();
    if (mRdC6 && mRdC7) { postRes.colortex6 = mRdC6.Get(); postRes.colortex7 = mRdC7.Get(); }
    float frameTimeSec = 0.0f;
    core::VibrantPtSettings postSettings{};
    int eyeMedium = 0;
    float ba[28]{};
    if (finalPostReady) {
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        frameTimeSec = (mQpcFreq.QuadPart > 0)
            ? static_cast<float>(static_cast<double>(nowQpc.QuadPart - g_PostStartQpc.QuadPart) / static_cast<double>(mQpcFreq.QuadPart))
            : 0.0f;
        postSettings = core::SettingsStore::Instance().Snapshot();
        eyeMedium = core::SettingsStore::Instance().EyeMedium();
        GetLiveBiomeAtmosphere(ba);
    }

    if (!hasForwardSplice && mGlassCompositeCb && mRdOpaqueDepthCopy && mRdC7) {
        // w48/W3b: Run CSGlassComposite BEFORE Stage D FinalPost when F1 hides forward pass (incl. waterless End/Nether)
        D3D12_RESOURCE_BARRIER opqSrv{}; opqSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        opqSrv.Transition.pResource = mRdOpaqueDepthCopy.Get(); opqSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        opqSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; opqSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        mainList->ResourceBarrier(1u, &opqSrv);
        abi::VibrantPtFrameResources glassRes = execRes; glassRes.colortex5 = hdrTarget; glassRes.colortex7 = mRdC7.Get(); glassRes.depthtex0 = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
        mGlassCompositeCb(mainList, glassRes, execRes.colortex1, mRdOpaqueDepthCopy.Get(), nullptr, nullptr);
        D3D12_RESOURCE_BARRIER pG[2]{};
        pG[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; pG[0].UAV.pResource = hdrTarget;
        pG[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; pG[1].Transition.pResource = mRdOpaqueDepthCopy.Get();
        pG[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; pG[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        pG[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        mainList->ResourceBarrier(2u, pG);
    }
    // Helper: synchronously hand the exact GPU-frame camSnap & environment to BedrockLOD right before RecordLodPasses
    // so distant LOD terrain renders with 0-frame lag and sub-pixel matrix parity during fast camera pans.
    auto syncLodCameraAndEnv = [&]() noexcept {
        abi::FrameConstants lodFc{};
        camSnap.FillFrameConstants(lodFc, camera::JitterSample{}, frameIdx,
                                   targets.width, targets.height, targets.width, targets.height, 0u);
        BedrockLodFrameInputV1 lodIn{};
        lodIn.structSize = sizeof(BedrockLodFrameInputV1);
        lodIn.abiVersion = BEDROCK_MOD_INTEROP_ABI_V2;
        std::memcpy(lodIn.viewMatrix, camSnap.View(), sizeof(lodIn.viewMatrix));
        std::memcpy(lodIn.projMatrixUnjittered, camSnap.Proj(), sizeof(lodIn.projMatrixUnjittered));
        std::memcpy(lodIn.cameraPos, camSnap.CameraPos(), sizeof(lodIn.cameraPos));
        lodIn.nearPlane       = camSnap.NearPlane();
        lodIn.farPlane        = camSnap.FarPlane();
        lodIn.fovRadians      = camSnap.FovRadians();
        lodIn.aspectRatio     = (targets.height > 0u)
            ? (static_cast<float>(targets.width) / static_cast<float>(targets.height))
            : camSnap.AspectRatio();
        lodIn.depthInverted   = camSnap.IsDepthInverted() ? 1u : 0u;
        const auto curTel     = core::SettingsStore::Instance().Telemetry();
        lodIn.dimensionId     = curTel.activeDimensionId;
        lodIn.sunDir[0]       = lodFc.sunDir[0];
        lodIn.sunDir[1]       = lodFc.sunDir[1];
        lodIn.sunDir[2]       = lodFc.sunDir[2];
        lodIn.sunRadiance[0]  = lodFc.sunRadiance[0];
        lodIn.sunRadiance[1]  = lodFc.sunRadiance[1];
        lodIn.sunRadiance[2]  = lodFc.sunRadiance[2];
        lodIn.sunElevationSin = lodFc.sunRadiance[3];
        lodIn.skyZenith[0]    = lodFc.skyZenith[0];
        lodIn.skyZenith[1]    = lodFc.skyZenith[1];
        lodIn.skyZenith[2]    = lodFc.skyZenith[2];
        lodIn.rainLevel       = lodFc.skyZenith[3];
        lodIn.skyHorizon[0]   = lodFc.skyHorizon[0];
        lodIn.skyHorizon[1]   = lodFc.skyHorizon[1];
        lodIn.skyHorizon[2]   = lodFc.skyHorizon[2];
        lodIn.fogColor[0]     = lodFc.skyHorizon[0];
        lodIn.fogColor[1]     = lodFc.skyHorizon[1];
        lodIn.fogColor[2]     = lodFc.skyHorizon[2];
        lodIn.timeOfDayNorm   = lodFc.skyHorizon[3];
        lodIn.thunderLevel    = curTel.activeThunderLevel;
        const bool isLowVramLod = postSettings.simulate4GbVram || (interop::InteropHost::Instance().VramTier() != 0u);
        const float maxSimpleStreamBlocks = static_cast<float>((postSettings.rtChunkDistance > 0)
            ? std::clamp(postSettings.rtChunkDistance, 8, 32)
            : (isLowVramLod ? 10 : 18)) * 16.0f;
        lodIn.detectedNativeRenderDistBlocks = std::clamp(
            std::min(interop::InteropHost::Instance().DetectedNativeDistBlocks(), maxSimpleStreamBlocks),
            96.0f, 1024.0f
        );
        lodIn.vramTier        = (postSettings.simulate4GbVram || interop::InteropHost::Instance().VramTier() != 0u) ? 1u : 0u;
        lodIn.preExposure     = 0.31f;
        lodIn.frameIndex      = frameIdx;
        lodIn.frameTimeSec    = frameTimeSec;
        lodIn.bypassToNativeVv = 0u;
        float lodCs[16]{};
        GetLiveCloudShape(lodCs);
        const float windDrift = lodCs[12] * 0.55f;
        lodIn.cloudWindOffsetX    = windDrift;
        lodIn.cloudWindOffsetZ    = windDrift * 0.14f;
        lodIn.cloudScale          = 1.0f;
        lodIn.cloudCoverage       = std::clamp(ba[8], 0.0f, 1.0f);
        lodIn.cloudShadowStrength = postSettings.enableCloudShadows ? postSettings.cloudShadowStrength : 0.0f;
        lodIn.animTimeSec         = frameTimeSec;
        lodIn.biomeHumidity       = std::clamp(ba[24] * 0.5f, 0.0f, 1.0f);
        lodIn.visualFlags         =
            (postSettings.enableCloudShadows       ? BEDROCK_LOD_VFLAG_CLOUD_SHADOWS       : 0u) |
            ((postSettings.renderType == 0)        ? BEDROCK_LOD_VFLAG_DITHER_TRACER       : 0u) |
            (postSettings.enablePhysicalAtmosphere ? BEDROCK_LOD_VFLAG_PHYSICAL_ATMOSPHERE : 0u) |
            (postSettings.enableValleyMist         ? BEDROCK_LOD_VFLAG_VALLEY_MIST         : 0u) |
            (postSettings.enableAlpenglow          ? BEDROCK_LOD_VFLAG_ALPENGLOW           : 0u) |
            (postSettings.enableLodWaterReflections ? BEDROCK_LOD_VFLAG_WATER_REFLECTIONS  : 0u);
        {
            uint32_t gShift24 = 0u, fShift24 = 0u;
            if (dxr::RenderDragonUnpackPass::TryGetLivePackShiftRgb24(gShift24, fShift24)) {
                lodIn.packGrassShiftRgb24   = gShift24 & 0xFFFFFFu;
                lodIn.packFoliageShiftRgb24 = fShift24 & 0xFFFFFFu;
            }
        }
        lodIn.lodRadianceScale    = 0.37f;
        lodIn.nightRadianceScale  = 1.0f;
        lodIn.waterReflExposure   = 1.0f;
        lodIn.cloudAltitudeBlocks = 192.0f;
        interop::InteropHost::Instance().NotifyCameraAndEnv(lodIn);
    };

    if (!hasForwardSplice && finalPostReady) {
        D3D12_RESOURCE_BARRIER f1Opq{};
        if (mRdOpaqueDepthCopy) {
            f1Opq.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; f1Opq.Transition.pResource = mRdOpaqueDepthCopy.Get(); f1Opq.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; f1Opq.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; f1Opq.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            mainList->ResourceBarrier(1u, &f1Opq);
        }
        BedrockLodOutputsV1 lodOutF1{};
        if (interop::InteropHost::Instance().HasProvider()) {
            syncLodCameraAndEnv();
            BedrockLodRenderContextV1 lodCtx{};
            lodCtx.structSize             = sizeof(BedrockLodRenderContextV1);
            lodCtx.abiVersion             = BEDROCK_MOD_INTEROP_ABI_V1;
            lodCtx.outputWidth            = targets.width;
            lodCtx.outputHeight           = targets.height;
            lodCtx.frameIndex             = frameIdx;
            lodCtx.d3d12YDown             = 1u;
            lodCtx.inNativeVvBypass       = 0u;
            lodCtx.nativeOpaqueDepth      = mRdOpaqueDepthCopy.Get();
            lodCtx.nativeTranslucentDepth = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
            lodCtx.nativeHandDepth        = nullptr;
            interop::InteropHost::Instance().RecordLodPasses(mDevice, mainList, lodCtx, lodOutF1);
        }
        g_FinalPostPass.Dispatch(
            mainList, postRes, execRes.colortex0, true, camSnap, postSettings, eyeMedium, frameTimeSec,
            ba[26], ba[27], mStateTracker->SpecAlbedoResource(), nullptr, nullptr, jitter,
            targets.gbuf1Unorm8, mRdOpaqueDepthCopy.Get(),
            lodOutF1.hasValidOutput ? &lodOutF1 : nullptr,
            mStateTracker->CurrVolumetricResource(),
            mRdOpaqueDepthCopy.Get()
        );
        if (mRdOpaqueDepthCopy) {
            std::swap(f1Opq.Transition.StateBefore, f1Opq.Transition.StateAfter);
            mainList->ResourceBarrier(1u, &f1Opq);
        }
        if (mRdC6 && mRdC7) {
            D3D12_RESOURCE_BARRIER c67ToUav[2]{};
            c67ToUav[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; c67ToUav[0].Transition.pResource = mRdC6.Get(); c67ToUav[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; c67ToUav[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; c67ToUav[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            c67ToUav[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; c67ToUav[1].Transition.pResource = mRdC7.Get(); c67ToUav[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; c67ToUav[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; c67ToUav[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            mainList->ResourceBarrier(2u, c67ToUav);
        }
    } else if (!hasForwardSplice && mRdOpaqueDepthCopy && mRdC6 && mRdC7) {
        D3D12_RESOURCE_BARRIER c67ToUav[2]{};
        c67ToUav[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; c67ToUav[0].Transition.pResource = mRdC6.Get(); c67ToUav[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; c67ToUav[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; c67ToUav[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        c67ToUav[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; c67ToUav[1].Transition.pResource = mRdC7.Get(); c67ToUav[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; c67ToUav[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; c67ToUav[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        mainList->ResourceBarrier(2u, c67ToUav);
    }

    if (FAILED(mainList->Close())) {
        WriteCalibrationLine("[RD_SPLICE] ERROR: mainList->Close() failed");
        return false;
    }
    if (hasForwardSplice) {
        // 5a. listCPre (before fwdBegIdx): Blit mHdrTarget (RGBA16F) -> deferredHdr (R11G11B10F)
        if (doTel) tel.WriteTimestamp(listCPre, telSlot, core::FrameTelemetry::kQ_CPreStart);
        const D3D12_RESOURCE_STATES fwdPreState = static_cast<D3D12_RESOURCE_STATES>(targets.forwardBeginBeforeState);
        if (!finalPostReady ||
            !g_FinalPostPass.BlitHdrToRenderTarget(listCPre, targets.deferredHdr, fwdPreState, targets.width, targets.height)) {
            WriteCalibrationLine("[RD_SPLICE] ERROR: BlitHdrToRenderTarget failed");
            return false;
        }
        if (doTel) {
            tel.WriteTimestamp(listCPre, telSlot, core::FrameTelemetry::kQ_CPreEnd);
            tel.ResolveSlice(listCPre, telSlot, core::FrameTelemetry::kQ_CPreStart, 2u);
        }
        if (FAILED(listCPre->Close())) {
            WriteCalibrationLine("[RD_SPLICE] ERROR: listCPre->Close() failed");
            return false;
        }

        // 5b. listC (after fwdEndIdx): Run Stage D FinalPost reading deferredHdr (with blended glass/portals) -> mRdOutputLdr
        if (doTel) tel.WriteTimestamp(listC, telSlot, core::FrameTelemetry::kQ_CStart);
        const D3D12_RESOURCE_STATES fwdPostState = static_cast<D3D12_RESOURCE_STATES>(targets.forwardEndAfterState);
        const bool needHdrStateFix = ((fwdPostState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0);
        ID3D12Resource* handDepthRes = nullptr;
        if (targets.handDepth != nullptr) {
            const D3D12_RESOURCE_DESC hdd = targets.handDepth->GetDesc();
            if (hdd.Width == targets.width && hdd.Height == targets.height) { handDepthRes = targets.handDepth; }
        }
        D3D12_RESOURCE_BARRIER prePost[8]{};
        uint32_t prePostCount = 0u;
        if (needHdrStateFix) {
            prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            prePost[prePostCount].Transition.pResource   = targets.deferredHdr;
            prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            prePost[prePostCount].Transition.StateBefore = fwdPostState;
            prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ++prePostCount;
        }
        if (handDepthRes != nullptr) {
            prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            prePost[prePostCount].Transition.pResource   = handDepthRes;
            prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            prePost[prePostCount].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ++prePostCount;
        }
        if (mRdOpaqueDepthCopy) {
            prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            prePost[prePostCount].Transition.pResource   = mRdOpaqueDepthCopy.Get();
            prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            prePost[prePostCount].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ++prePostCount;
        }
        ID3D12Resource* fwdDepthStencilRes = nullptr;
        if (targets.opaqueDepth != nullptr && targets.opaqueDepth != handDepthRes) {
            const D3D12_RESOURCE_DESC odd = targets.opaqueDepth->GetDesc();
            if (odd.Width == targets.width && odd.Height == targets.height) {
                fwdDepthStencilRes = targets.opaqueDepth;
                prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                prePost[prePostCount].Transition.pResource   = fwdDepthStencilRes;
                prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                prePost[prePostCount].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                ++prePostCount;
            }
        }
        if (prePostCount > 0u) { listC->ResourceBarrier(prePostCount, prePost); }
        if (mGlassCompositeCb && mRdOpaqueDepthCopy && mRdC7) {
            abi::VibrantPtFrameResources glassRes = execRes; glassRes.colortex5 = hdrTarget; glassRes.colortex7 = mRdC7.Get(); glassRes.depthtex0 = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
            mGlassCompositeCb(listC, glassRes, targets.deferredHdr, mRdOpaqueDepthCopy.Get(), handDepthRes, fwdDepthStencilRes);
            D3D12_RESOURCE_BARRIER uavG{};
            uavG.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavG.UAV.pResource = hdrTarget;
            listC->ResourceBarrier(1u, &uavG);
        }
        if (doTel) tel.WriteTimestamp(listC, telSlot, core::FrameTelemetry::kQ_PostGlass);

        if (finalPostReady) {
            BedrockLodOutputsV1 lodOutFwd{};
            if (interop::InteropHost::Instance().HasProvider()) {
                syncLodCameraAndEnv();
                BedrockLodRenderContextV1 lodCtx{};
                lodCtx.structSize             = sizeof(BedrockLodRenderContextV1);
                lodCtx.abiVersion             = BEDROCK_MOD_INTEROP_ABI_V1;
                lodCtx.outputWidth            = targets.width;
                lodCtx.outputHeight           = targets.height;
                lodCtx.frameIndex             = frameIdx;
                lodCtx.d3d12YDown             = 1u;
                lodCtx.inNativeVvBypass       = 0u;
                lodCtx.nativeOpaqueDepth      = mRdOpaqueDepthCopy.Get();
                lodCtx.nativeTranslucentDepth = hasTranslucentSplice ? targets.translucentDepth : mRdOpaqueDepthCopy.Get();
                lodCtx.nativeHandDepth        = handDepthRes;
                interop::InteropHost::Instance().RecordLodPasses(mDevice, listC, lodCtx, lodOutFwd);
            }
            g_FinalPostPass.Dispatch(
                listC, postRes, execRes.colortex0, true, camSnap, postSettings, eyeMedium, frameTimeSec,
                ba[26], ba[27], mStateTracker->SpecAlbedoResource(), targets.deferredHdr, handDepthRes, jitter,
                targets.gbuf1Unorm8, mRdOpaqueDepthCopy.Get(),
                lodOutFwd.hasValidOutput ? &lodOutFwd : nullptr,
                mStateTracker->CurrVolumetricResource(),
                fwdDepthStencilRes ? fwdDepthStencilRes : mRdOpaqueDepthCopy.Get()
            );
        }

        for (uint32_t bi = 0u; bi < prePostCount; ++bi) {
            std::swap(prePost[bi].Transition.StateBefore, prePost[bi].Transition.StateAfter);
        }
        if (mRdC6 && mRdC7) {
            // Restore mRdC6 & mRdC7 NON_PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS once at end of listC
            prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            prePost[prePostCount].Transition.pResource   = mRdC6.Get();
            prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            prePost[prePostCount].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ++prePostCount;
            prePost[prePostCount].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            prePost[prePostCount].Transition.pResource   = mRdC7.Get();
            prePost[prePostCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            prePost[prePostCount].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            prePost[prePostCount].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ++prePostCount;
        }
        if (prePostCount > 0u) {
            listC->ResourceBarrier(prePostCount, prePost);
        }
        if (doTel) {
            tel.WriteTimestamp(listC, telSlot, core::FrameTelemetry::kQ_PostFinalPost);
            tel.ResolveSlice(listC, telSlot, core::FrameTelemetry::kQ_CStart, 3u);
        }

        if (FAILED(listC->Close())) {
            WriteCalibrationLine("[RD_SPLICE] ERROR: listC->Close() failed");
            return false;
        }
    }

    // 6. listB: Copy mRdOutputLdr -> Mojang preHudLdr before HUD pass
    if (doTel) tel.WriteTimestamp(listB, telSlot, core::FrameTelemetry::kQ_BStart);
    const D3D12_RESOURCE_STATES preHudSrvState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_RESOURCE_BARRIER preCopy[2]{};
    preCopy[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    preCopy[0].Transition.pResource   = targets.preHudLdr;
    preCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    preCopy[0].Transition.StateBefore = preHudSrvState;
    preCopy[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    preCopy[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    preCopy[1].Transition.pResource   = mRdOutputLdr.Get();
    preCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    preCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    preCopy[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    listB->ResourceBarrier(2u, preCopy);

    listB->CopyResource(targets.preHudLdr, mRdOutputLdr.Get());

    std::swap(preCopy[0].Transition.StateBefore, preCopy[0].Transition.StateAfter);
    std::swap(preCopy[1].Transition.StateBefore, preCopy[1].Transition.StateAfter);
    listB->ResourceBarrier(2u, preCopy);
    if (doTel) {
        tel.WriteTimestamp(listB, telSlot, core::FrameTelemetry::kQ_BEnd);
        tel.ResolveSlice(listB, telSlot, core::FrameTelemetry::kQ_BStart, 2u);
    }

    if (FAILED(listB->Close())) {
        WriteCalibrationLine("[RD_SPLICE] ERROR: listB->Close() failed");
        return false;
    }

    // Advance ping-pong only after every splice command list closed cleanly and is about to be submitted!
    mStateTracker->AdvanceRenderDragonPingPong();

    {
        std::lock_guard<std::mutex> lock(mMutex);
        mFrameRes.renderWidth  = scaledW;
        mFrameRes.renderHeight = scaledH;
        mFrameRes.outputWidth  = targets.width;
        mFrameRes.outputHeight = targets.height;
        g_LoggedRenderW        = scaledW;
        g_LoggedRenderH        = scaledH;
        mLastDlssOk            = dlssOk;
        mCamera.CommitExecutedFrame();
        LARGE_INTEGER rdCpuEnd{}; QueryPerformanceCounter(&rdCpuEnd);
        if (mQpcFreq.QuadPart > 0) {
            const double totalRecMs = (static_cast<double>(rdCpuEnd.QuadPart - rdCpuStart.QuadPart) * 1000.0) / static_cast<double>(mQpcFreq.QuadPart);
            mLastCpuPreDxrMs = rdPreDxrMs;
            mLastCpuDxrMs    = (totalRecMs > rdPreDxrMs) ? (totalRecMs - rdPreDxrMs) : 0.0;
            tel.RecordCpuTimings(mLastCpuPreDxrMs, mLastCpuDxrMs, mLastCpuPresentMs);
        }
        mResetDlssHistory      = false;
        if (mPendingResizeResetFrames > 0u) {
            --mPendingResizeResetFrames;
        }
        SetResizeResetFramesRemaining(mPendingResizeResetFrames);
        if (!mRdSpliceLogged) {
            mRdSpliceLogged = true;
            char sb[224]{};
            std::snprintf(
                sb, sizeof(sb),
                "[RD_SPLICE] Active! render=%ux%u out=%ux%u dlssOk=%d",
                scaledW, scaledH, targets.width, targets.height, dlssOk ? 1 : 0
            );
            WriteCalibrationLine(sb);
        }
    }
    return true;
}

void D3D12Runtime::ExecuteLightingAndDLSSRR(ID3D12GraphicsCommandList* cmdList) {
    if (cmdList == nullptr || mStateTracker == nullptr || mStreamline == nullptr || mDevice == nullptr) {
        return;
    }

    LARGE_INTEGER dxrQpcStart{};
    QueryPerformanceCounter(&dxrQpcStart);

    abi::VibrantPtFrameResources      res{};
    TrackedFrameStates            trackedStates{};
    camera::CameraHistoryTracker camSnap{};
    ID3D12Resource*              tlas         = nullptr;
    camera::JitterSample         jitter{};
    uint32_t                     frameIdx     = 0u;
    bool                         resetHist    = false;
    bool                         logOnce      = false;
    bool                         doCaptureHdr = false;
    bool                         logSkip      = false;

    Microsoft::WRL::ComPtr<ID3D12Resource> keepC0, keepC1, keepC2, keepC3, keepC4, keepC5, keepC6, keepC7, keepD0, keepOpqD;
    bool hasOpaqueDepth = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (g_ReloadCooldownFrames > 0u) {
            --g_ReloadCooldownFrames;
            return;
        }
        res = mFrameRes;
        if (!res.IsComplete() ||
            res.renderWidth < 64u || res.renderHeight < 64u ||
            res.outputWidth < 64u || res.outputHeight < 64u ||
            res.colortex0 == res.colortex5 ||
            res.colortex0 == res.colortex3 ||
            res.colortex3 == res.colortex5) {
            return;
        }
        ++mTriggerCount;
        keepC0 = res.colortex0;
        keepC1 = res.colortex1;
        keepC2 = res.colortex2;
        keepC3 = res.colortex3;
        keepC4 = res.colortex4;
        keepC5 = res.colortex5;
        keepC6 = res.colortex6;
        keepC7 = res.colortex7;
        keepD0 = res.depthtex0;
        hasOpaqueDepth = (mOpaqueDepthCopiedThisFrame && mOpaqueDepthTex != nullptr);
        if (hasOpaqueDepth) keepOpqD = mOpaqueDepthTex;

        auto stateOf = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES fallback) noexcept {
            auto it = mTrackedResourceStates.find(r);
            return (it != mTrackedResourceStates.end()) ? it->second : fallback;
        };
        trackedStates.colortex0 = stateOf(res.colortex0, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex1 = stateOf(res.colortex1, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex2 = stateOf(res.colortex2, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex3 = stateOf(res.colortex3, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex4 = stateOf(res.colortex4, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex5 = stateOf(res.colortex5, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        trackedStates.colortex6 = stateOf(res.colortex6, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.colortex7 = stateOf(res.colortex7, D3D12_RESOURCE_STATE_RENDER_TARGET);
        trackedStates.depthtex0 = stateOf(res.depthtex0, D3D12_RESOURCE_STATE_DEPTH_WRITE);

        camSnap      = g_HasLatchedGbufferCamera ? g_LatchedGbufferCamera : mCamera;
        tlas         = mTlasResource;
        jitter       = mCurrJitter;
        frameIdx     = mFrameIndex;
        resetHist    = mResetDlssHistory || (mPendingResizeResetFrames > 0u);
        doCaptureHdr = (mCaptureActive && mCaptureDumpHdr && mCaptureWrittenCount < 2u);
        logOnce      = !mCalibExecLogged;
        if (logOnce) {
            mCalibExecLogged = true;
        }
        logSkip = (mSkipLogCount < 8u);
    }

    const D3D12_RESOURCE_DESC descC0 = res.colortex0->GetDesc();
    const D3D12_RESOURCE_DESC descC1 = res.colortex1->GetDesc();
    const D3D12_RESOURCE_DESC descC2 = res.colortex2->GetDesc();
    const D3D12_RESOURCE_DESC descC3 = res.colortex3->GetDesc();
    const D3D12_RESOURCE_DESC descC4 = res.colortex4->GetDesc();
    const D3D12_RESOURCE_DESC descC5 = res.colortex5->GetDesc();
    const D3D12_RESOURCE_DESC descD0 = res.depthtex0->GetDesc();
    const bool dimsMatch =
        (descC0.Width == res.renderWidth && descC0.Height == res.renderHeight) &&
        (descC1.Width == res.renderWidth && descC1.Height == res.renderHeight) &&
        (descC2.Width == res.renderWidth && descC2.Height == res.renderHeight) &&
        (descC3.Width == res.renderWidth && descC3.Height == res.renderHeight) &&
        (descC4.Width == res.renderWidth && descC4.Height == res.renderHeight) &&
        (descD0.Width == res.renderWidth && descD0.Height == res.renderHeight) &&
        (descC5.Width == res.outputWidth && descC5.Height == res.outputHeight);
    if (!dimsMatch) {
        if (logSkip) {
            std::lock_guard<std::mutex> lock(mMutex);
            ++mSkipLogCount;
            char sb[256]{};
            std::snprintf(
                sb, sizeof(sb),
                "[EXEC_SKIP_DIMS] render=%ux%u out=%ux%u c0=%llux%u c5=%llux%u",
                res.renderWidth, res.renderHeight, res.outputWidth, res.outputHeight,
                static_cast<unsigned long long>(descC0.Width), descC0.Height,
                static_cast<unsigned long long>(descC5.Width), descC5.Height
            );
            WriteCalibrationLine(sb);
        }
        return;
    }

    const bool c0HasUav = (descC0.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const bool c5HasUav = (descC5.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (!c0HasUav || !c5HasUav) {
        if (logSkip) {
            std::lock_guard<std::mutex> lock(mMutex);
            ++mSkipLogCount;
            char skipBuf[512]{};
            std::snprintf(
                skipBuf, sizeof(skipBuf),
                "[EXEC_SKIP] missing UAV flag c0=%p(fmt=%u,flags=0x%X,uav=%d) "
                "c5=%p(fmt=%u,flags=0x%X,uav=%d) c1=%p c2=%p c3=%p c4=%p d0=%p",
                static_cast<void*>(res.colortex0), static_cast<unsigned>(descC0.Format),
                static_cast<unsigned>(descC0.Flags), c0HasUav ? 1 : 0,
                static_cast<void*>(res.colortex5), static_cast<unsigned>(descC5.Format),
                static_cast<unsigned>(descC5.Flags), c5HasUav ? 1 : 0,
                static_cast<void*>(res.colortex1), static_cast<void*>(res.colortex2),
                static_cast<void*>(res.colortex3), static_cast<void*>(res.colortex4),
                static_cast<void*>(res.depthtex0)
            );
            WriteCalibrationLine(skipBuf);
        }
        return;
    }

    ScopedInternalGuard guard;

    uint32_t scaledW = res.renderWidth;
    uint32_t scaledH = res.renderHeight;
    const sl::DLSSMode activeMode = mStreamline ? mStreamline->QualityMode() : sl::DLSSMode::eDLAA;
    if (mStreamline != nullptr && mStreamline->IsDLSSRRSupported() && activeMode != sl::DLSSMode::eDLAA) {
        static uint32_t     sOptOutW = 0u, sOptOutH = 0u, sOptScaledW = 0u, sOptScaledH = 0u;
        static sl::DLSSMode sOptMode = sl::DLSSMode::eCount;
        if (sOptOutW != res.outputWidth || sOptOutH != res.outputHeight || sOptMode != activeMode) {
            uint32_t qW = res.renderWidth, qH = res.renderHeight;
            mStreamline->QueryOptimalSettings(res.outputWidth, res.outputHeight, qW, qH);
            sOptOutW    = res.outputWidth;
            sOptOutH    = res.outputHeight;
            sOptMode    = activeMode;
            sOptScaledW = qW;
            sOptScaledH = qH;
        }
        scaledW = std::clamp(sOptScaledW & ~1u, 16u, res.renderWidth);
        scaledH = std::clamp(sOptScaledH & ~1u, 16u, res.renderHeight);
    }

    // P3: M3a Texel Cache + DLSS SR (off | dlaa | quality | balanced; default dlaa)
    const bool srOff = !GetLiveTuning().enableDlssRr || (activeMode == sl::DLSSMode::eOff);
    bool useScaled =
        !srOff &&
        (activeMode != sl::DLSSMode::eDLAA) &&
        (scaledW < res.renderWidth || scaledH < res.renderHeight) &&
        mStreamline != nullptr && mStreamline->IsDLSSRRSupported();
    if (useScaled) {
        if (!mStateTracker->EnsureScaledResources(mDevice, scaledW, scaledH) ||
            !g_DownsamplePass.Initialize(mDevice)) {
            useScaled = false;
        }
    }

    abi::VibrantPtFrameResources opaqueRes = res;
    if (hasOpaqueDepth && keepOpqD) { opaqueRes.depthtex0 = keepOpqD.Get(); }
    abi::VibrantPtFrameResources execRes = opaqueRes;
    if (useScaled) {
        execRes.colortex0    = mStateTracker->ScaledColor0();
        execRes.colortex1    = mStateTracker->ScaledColor1();
        execRes.colortex2    = mStateTracker->ScaledColor2();
        execRes.colortex3    = mStateTracker->ScaledColor3();
        execRes.colortex4    = mStateTracker->ScaledColor4();
        execRes.depthtex0    = mStateTracker->ScaledDepth();
        execRes.renderWidth  = scaledW;
        execRes.renderHeight = scaledH;
    }

    if (activeMode != g_LoggedDlssMode ||
        execRes.renderWidth != g_LoggedRenderW ||
        execRes.renderHeight != g_LoggedRenderH) {
        g_LoggedDlssMode = activeMode;
        g_LoggedRenderW  = execRes.renderWidth;
        g_LoggedRenderH  = execRes.renderHeight;
        char modeBuf[192]{};
        std::snprintf(
            modeBuf, sizeof(modeBuf),
            "[DLSS_MODE] mode=%s scaled=%d render=%ux%u out=%ux%u",
            DlssModeName(activeMode), useScaled ? 1 : 0,
            execRes.renderWidth, execRes.renderHeight,
            execRes.outputWidth, execRes.outputHeight
        );
        WriteCalibrationLine(modeBuf);
    }

    if (!mStateTracker->EnsureAuxiliaryResources(mDevice, execRes.renderWidth, execRes.renderHeight)) {
        return;
    }

    EnsureTimestampResources();
    if (doCaptureHdr) {
        if (!EnsureCaptureResources(res.colortex5->GetDesc(), execRes.colortex0, res.colortex5, true)) {
            doCaptureHdr = false;
        }
    }

    const bool     doTs   = (mTimestampHeap != nullptr && mTimestampReadback != nullptr && mGpuTimestampFreq > 0ull);
    const uint32_t tsSlot = mTimestampWriteIdx % kTimestampRingSlots;
    const uint32_t tsBase = tsSlot * kQueriesPerSlot;

    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 0u);
    }

    // Pre-DXR: Build budgeted pending BLASes and per-frame TLAS before Barrier Set 1
    uint32_t activeTlas    = 0u;
    uint32_t activeEmit    = 0u;
    double   cpuPreDxrMs   = 0.0;
    if (mPreDxrCb) {
        LARGE_INTEGER preQpc0{}, preQpc1{}, qpcFreq{};
        QueryPerformanceFrequency(&qpcFreq);
        QueryPerformanceCounter(&preQpc0);
        mPreDxrCb(cmdList, camSnap);
        QueryPerformanceCounter(&preQpc1);
        if (qpcFreq.QuadPart > 0) {
            cpuPreDxrMs =
                static_cast<double>(preQpc1.QuadPart - preQpc0.QuadPart) * 1000.0 /
                static_cast<double>(qpcFreq.QuadPart);
        }
        std::lock_guard<std::mutex> lock(mMutex);
        tlas       = mTlasResource;
        activeTlas = mActiveTlasInstances;
        activeEmit = mActiveEmissiveCount;
    }

    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 1u);
    }

    // Barrier Set 1: G-Buffer outputs -> Downsample / DXR RayQuery inputs/outputs (+ TLAS UAV barrier)
    mStateTracker->TransitionPreDXR(cmdList, res, trackedStates, tlas, useScaled);

    if (useScaled) {
        const auto liveTuning = GetLiveTuning();
        std::vector<abi::EntityMotionBox> entSnap;
        if (liveTuning.entityMotionVectors) {
            std::lock_guard<std::mutex> elk(g_EntityMotionMutex);
            entSnap = g_EntityMotionBoxes;
        }
        g_DownsamplePass.Dispatch(
            cmdList, opaqueRes, *mStateTracker, camSnap,
            entSnap.empty() ? nullptr : entSnap.data(),
            static_cast<uint32_t>(entSnap.size()),
            liveTuning.entityMotionVectors,
            res.renderWidth, res.renderHeight,
            execRes.renderWidth, execRes.renderHeight
        );
        mStateTracker->TransitionPostDownsample(cmdList);
    }
    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 2u);
    }

    // Stage B: RayQuery cs_6_5 compute pass (at internal DLSS render resolution)
    if (mRayQueryCb) {
        mRayQueryCb(
            cmdList, execRes, *mStateTracker, camSnap, jitter, frameIdx,
            doTs ? mTimestampHeap.Get() : nullptr, tsBase
        );
    } else if (doTs) {
        for (uint32_t qi = 3u; qi <= 9u; ++qi) {
            cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + qi);
        }
    }

    // Barrier Set 2: UAVs -> NON_PIXEL_SHADER_RESOURCE, colortex5 -> UNORDERED_ACCESS
    mStateTracker->TransitionPreDLSSRR(cmdList, execRes);

    if (doCaptureHdr && mHdrReadbackC0) {
        RecordHdrTapCopy(
            cmdList, execRes.colortex0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            mHdrReadbackC0.Get(), mHdrFootprintC0
        );
    }

    // Zero-copy HDR target owned by FinalPostPass (DLSS-RR + CSTranslucent render directly into it)
    ID3D12Resource* hdrTarget = g_FinalPostPass.PrepareHdrTarget(mDevice, res.outputWidth, res.outputHeight);
    const bool      useZeroCopyHdr = (hdrTarget != nullptr);
    abi::VibrantPtFrameResources dlssExecRes = execRes;
    abi::VibrantPtFrameResources transRes    = res;
    if (useZeroCopyHdr) {
        dlssExecRes.colortex5 = hdrTarget;
        transRes.colortex5    = hdrTarget;
    }

    // Stage C: P3 DLSS-RR (or bypass CopyResource when SR_MODE=off)
    const bool dlssOk = srOff ? false : mStreamline->Evaluate(
        cmdList,
        dlssExecRes,
        mStateTracker->RoughnessResource(),
        mStateTracker->SpecHitDistResource(),
        mStateTracker->SpecAlbedoResource(),
        camSnap,
        jitter,
        frameIdx,
        resetHist
    );

    if (!dlssOk && execRes.renderWidth == execRes.outputWidth && execRes.renderHeight == execRes.outputHeight) {
        ID3D12Resource* dstHdr = useZeroCopyHdr ? hdrTarget : res.colortex5;
        D3D12_RESOURCE_BARRIER toCopy[2]{};
        toCopy[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[0].Transition.pResource   = res.colortex0;
        toCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        toCopy[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCopy[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[1].Transition.pResource   = dstHdr;
        toCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopy[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cmdList->ResourceBarrier(2u, toCopy);

        cmdList->CopyResource(dstHdr, res.colortex0);

        D3D12_RESOURCE_BARRIER fromCopy[2] = { toCopy[0], toCopy[1] };
        std::swap(fromCopy[0].Transition.StateBefore, fromCopy[0].Transition.StateAfter);
        std::swap(fromCopy[1].Transition.StateBefore, fromCopy[1].Transition.StateAfter);
        cmdList->ResourceBarrier(2u, fromCopy);
    }

    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 10u);
    }

    // Stage C2: Native-res Revox translucent glass & water composite onto HDR target
    if (mTranslucentCb && res.colortex6 != nullptr && res.colortex7 != nullptr) {
        D3D12_RESOURCE_BARRIER uavC5{};
        uavC5.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavC5.UAV.pResource = transRes.colortex5;
        cmdList->ResourceBarrier(1u, &uavC5);
        mTranslucentCb(cmdList, transRes, opaqueRes.depthtex0);
    }

    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 11u);
    }

    // Stage D (Phase 1 Native HLSL Post-Processing): 1/4-res Dual-Kawase bloom + CSFinalPost -> colortex5
    if (g_FinalPostPass.Initialize(mDevice)) {
        if (!useZeroCopyHdr) {
            D3D12_RESOURCE_BARRIER uavC5Post{};
            uavC5Post.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavC5Post.UAV.pResource = res.colortex5;
            cmdList->ResourceBarrier(1u, &uavC5Post);
        }

        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const float frameTimeSec = (mQpcFreq.QuadPart > 0)
            ? static_cast<float>(static_cast<double>(nowQpc.QuadPart - g_PostStartQpc.QuadPart) / static_cast<double>(mQpcFreq.QuadPart))
            : 0.0f;

        const core::VibrantPtSettings postSettings = core::SettingsStore::Instance().Snapshot();
        const int eyeMedium = core::SettingsStore::Instance().EyeMedium();
        float ba[28]{};
        GetLiveBiomeAtmosphere(ba);
        g_FinalPostPass.Dispatch(
            cmdList, res, execRes.colortex0, useZeroCopyHdr, camSnap, postSettings, eyeMedium, frameTimeSec,
            ba[26], ba[27], mStateTracker->SpecAlbedoResource()
        );
    }

    // Barrier Set 3: colortex5 -> PIXEL_SHADER_RESOURCE (or saved SRV state) and restore RenderDragon G-buffers
    mStateTracker->TransitionPreFinal(cmdList, res);

    if (doTs) {
        cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, tsBase + 12u);
        cmdList->ResolveQueryData(
            mTimestampHeap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP,
            tsBase,
            13u,
            mTimestampReadback.Get(),
            static_cast<UINT64>(tsBase) * sizeof(uint64_t)
        );
    }

    const D3D12_RESOURCE_STATES srvMask =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES colortex5After =
        ((trackedStates.colortex5 & srvMask) != 0)
            ? trackedStates.colortex5
            : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    if (doCaptureHdr && mHdrReadbackC5) {
        RecordHdrTapCopy(
            cmdList, res.colortex5, colortex5After,
            mHdrReadbackC5.Get(), mHdrFootprintC5
        );
        mHdrCopiedThisFrame = true;
    }

    LARGE_INTEGER dxrQpcEnd{}, dxrQpcFreq{};
    QueryPerformanceFrequency(&dxrQpcFreq);
    QueryPerformanceCounter(&dxrQpcEnd);
    const double cpuDxrMs =
        (dxrQpcFreq.QuadPart > 0)
            ? (static_cast<double>(dxrQpcEnd.QuadPart - dxrQpcStart.QuadPart) * 1000.0 /
               static_cast<double>(dxrQpcFreq.QuadPart))
            : 0.0;

    bool logFirstTlas = false;
    bool logDlssFail  = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mLastCpuPreDxrMs = cpuPreDxrMs;
        mLastCpuDxrMs    = cpuDxrMs;
        mCamera.CommitExecutedFrame();
        mResetDlssHistory = false;
        if (mPendingResizeResetFrames > 0u) {
            --mPendingResizeResetFrames;
        }
        SetResizeResetFramesRemaining(mPendingResizeResetFrames);
        mLastDlssOk       = dlssOk;
        if (!dlssOk && mDlssFailLogCount < 8u) {
            ++mDlssFailLogCount;
            logDlssFail = true;
        }
        if (activeTlas > 0u && !mCalibTlasLogged) {
            mCalibTlasLogged = true;
            logFirstTlas     = true;
        }
        mTrackedResourceStates[res.colortex5] = colortex5After;
        if (doTs) {
            mTsSlotExecuted[tsSlot] = true;
            mTsSlotHasFinal[tsSlot] = false;
            mTsSlotFrameIdx[tsSlot] = frameIdx;
            mActiveTsSlot           = tsSlot;
            mActiveTsCmdList        = cmdList;
            mActiveTsFrameValid     = true;
        }
    }

    if (logDlssFail) {
        char fbBuf[256]{};
        std::snprintf(
            fbBuf, sizeof(fbBuf),
            "[DLSS_FALLBACK] frame=%u step=%s slRes=%d",
            frameIdx, mStreamline->LastErrorStep(), mStreamline->LastSlResult()
        );
        WriteCalibrationLine(fbBuf);
    }

    if (logFirstTlas) {
        char tlasBuf[256]{};
        std::snprintf(
            tlasBuf, sizeof(tlasBuf),
            "[EXEC_TLAS] frame=%u tlas=%u emit=%u dlssOk=%d slStep=%s slRes=%d",
            frameIdx,
            activeTlas,
            activeEmit,
            dlssOk ? 1 : 0,
            mStreamline->LastErrorStep(),
            mStreamline->LastSlResult()
        );
        WriteCalibrationLine(tlasBuf);
    }

    if (logOnce) {
        char execBuf[768]{};
        std::snprintf(
            execBuf, sizeof(execBuf),
            "[EXEC] tid=%lu render=%ux%u out=%ux%u dlssOk=%d slStep=%s slRes=%d "
            "c0=%p(0x%X) c1=%p(0x%X) c2=%p(0x%X) c3=%p(0x%X) c4=%p(0x%X) c5=%p(0x%X) d0=%p(0x%X)",
            static_cast<unsigned long>(GetCurrentThreadId()),
            res.renderWidth, res.renderHeight, res.outputWidth, res.outputHeight, dlssOk ? 1 : 0,
            mStreamline->LastErrorStep(), mStreamline->LastSlResult(),
            static_cast<void*>(res.colortex0), static_cast<unsigned>(trackedStates.colortex0),
            static_cast<void*>(res.colortex1), static_cast<unsigned>(trackedStates.colortex1),
            static_cast<void*>(res.colortex2), static_cast<unsigned>(trackedStates.colortex2),
            static_cast<void*>(res.colortex3), static_cast<unsigned>(trackedStates.colortex3),
            static_cast<void*>(res.colortex4), static_cast<unsigned>(trackedStates.colortex4),
            static_cast<void*>(res.colortex5), static_cast<unsigned>(trackedStates.colortex5),
            static_cast<void*>(res.depthtex0), static_cast<unsigned>(trackedStates.depthtex0)
        );
        WriteCalibrationLine(execBuf);
    }
}

bool D3D12Runtime::RecordSimplePtSplice(
    ID3D12GraphicsCommandList4*         cmdList,
    const RenderDragonFrameTargets&     targets,
    const camera::CameraHistoryTracker& camSnap,
    uint32_t                            frameIdx,
    uint32_t                            slotIdx,
    uint64_t                            completedFence,
    uint64_t                            nextFenceVal,
    D3D12_RESOURCE_STATES               curColorState,
    D3D12_RESOURCE_STATES               curDepthState,
    bool                                runLod,
    ID3D12CommandList* const*           submittedLists,
    uint32_t                            actorStartIdx,
    uint32_t                            actorEndIdx
) noexcept {
    if (cmdList == nullptr || mDevice == nullptr || mStateTracker == nullptr || mStreamline == nullptr ||
        !mRayQueryCb || targets.simpleColor == nullptr || targets.simpleDepth == nullptr ||
        targets.simpleWidth == 0u || targets.simpleHeight == 0u) {
        return false;
    }

    auto& sf = SimpleGBufferFrontend::Instance();
    if (!sf.IsEnabled() || !sf.GpuTerrain().ArePipelinesReady()) {
        return false;
    }

    const uint32_t outW = targets.simpleWidth;
    const uint32_t outH = targets.simpleHeight;
    if (!mRdOutputLdr || mRdOutputW != outW || mRdOutputH != outH) {
        return false;
    }

    // 1. Sync Streamline settings & query optimal internal DLSS-RR resolution (e.g. 1280x720 or 1920x1080 -> 4K)
    SyncSettingsStoreToStreamline(mStreamline);
    const core::VibrantPtSettings postSettings = core::SettingsStore::Instance().Snapshot();
    const bool srOff = (postSettings.lightingPipeline == 1 && !postSettings.enableRtDlssSr) || !postSettings.enableDlssRr;
    uint32_t scaledW = outW;
    uint32_t scaledH = outH;
    if (!srOff && mStreamline->IsActiveUpscalerSupported()) {
        uint32_t optW = 0u, optH = 0u;
        mStreamline->QueryOptimalSettings(outW, outH, optW, optH);
        if (optW >= 320u && optH >= 180u) {
            scaledW = optW;
            scaledH = optH;
        }
    }
    if (scaledW == 0u || scaledH == 0u) {
        scaledW = outW;
        scaledH = outH;
    }

    const bool isLowVramSimple = postSettings.simulate4GbVram || (interop::InteropHost::Instance().VramTier() != 0u);
    const bool useNative4kGbuf = !isLowVramSimple && (scaledW < outW) && (scaledH < outH) && sf.HasDownsamplePipeline();
    const uint32_t gbufW       = useNative4kGbuf ? outW : scaledW;
    const uint32_t gbufH       = useNative4kGbuf ? outH : scaledH;
    const bool useSimpleTrans  = !isLowVramSimple && (gbufW == outW) && (gbufH == outH) &&
                                 sf.GpuTerrain().HasTranslucentPipeline();

    if (!mStateTracker->EnsureAuxiliaryResources(mDevice, scaledW, scaledH) ||
        !mStateTracker->EnsureScaledResources(mDevice, scaledW, scaledH) ||
        !sf.EnsureRenderTargets(gbufW, gbufH, useSimpleTrans)) {
        return false;
    }
    ID3D12Resource* hdrTarget = g_FinalPostPass.PrepareHdrTarget(mDevice, outW, outH);
    const bool finalPostReady = g_FinalPostPass.Initialize(mDevice);
    if (hdrTarget == nullptr || !finalPostReady) {
        return false;
    }

    // 2. Build Reverse-Z camera for SimpleGBufferFrontend + DXR + DLSS-RR + FinalPost
    float projRev[16]{};
    terrain::GpuDrivenTerrain::ConvertToReverseZViewProj(camSnap.Proj(), camSnap.IsDepthInverted(), projRev);
    mSimplePtCam.SetCurrentCamera(
        camSnap.View(), projRev, camSnap.CameraPos(),
        camSnap.NearPlane(), camSnap.FarPlane(), camSnap.FovRadians(),
        (outH > 0u) ? (static_cast<float>(outW) / static_cast<float>(outH)) : camSnap.AspectRatio(),
        true /*depthInverted: Reverse-Z D32_FLOAT*/
    );
    mSimplePtCam.CopyEnvironmentFrom(camSnap);

    camera::JitterSample jitter = (!srOff && mStreamline->IsActiveUpscalerSupported())
        ? camera::ComputeHaltonJitter(frameIdx, scaledW, scaledH, outW)
        : camera::JitterSample{};

    bool resetHist = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        resetHist         = mResetDlssHistory || !mSimplePtCam.HasPrevFrame() || (mPendingResizeResetFrames > 0u);
        mResetDlssHistory = false;
        mFrameRes.renderWidth  = scaledW;
        mFrameRes.renderHeight = scaledH;
        mFrameRes.outputWidth  = outW;
        mFrameRes.outputHeight = outH;
    }

    // Exact 3x3 / 2x2 sub-pixel sampling of native-4K unjittered G-buffer (1:1 parity with Vibrant Visuals mode:
    // honors subpixelUnpackJitter=false default for rock-steady zero-jitter 4K final across UltraPerf..DLAA!)
    uint32_t subOx = 0u, subOy = 0u;
    bool useExactSubPx = false;
    if (useNative4kGbuf) {
        if (postSettings.subpixelUnpackJitter &&
            !srOff && mStreamline->IsActiveUpscalerSupported() && !resetHist) {
            if (outW == scaledW * 3u && outH == scaledH * 3u) {
                static constexpr uint32_t kSub3[9][2] = {
                    {1u,1u}, {0u,0u}, {2u,2u}, {0u,2u}, {2u,0u}, {1u,0u}, {2u,1u}, {0u,1u}, {1u,2u}
                };
                const uint32_t sIdx = frameIdx % 9u;
                subOx = kSub3[sIdx][0]; subOy = kSub3[sIdx][1];
                jitter.xPx = 0.5f - (static_cast<float>(subOx) + 0.5f) / 3.0f;
                jitter.yPx = 0.5f - (static_cast<float>(subOy) + 0.5f) / 3.0f;
                useExactSubPx = true;
            } else if (outW == scaledW * 2u && outH == scaledH * 2u) {
                static constexpr uint32_t kSub2[4][2] = { {0u,0u}, {1u,1u}, {1u,0u}, {0u,1u} };
                const uint32_t sIdx = frameIdx % 4u;
                subOx = kSub2[sIdx][0]; subOy = kSub2[sIdx][1];
                jitter.xPx = 0.5f - (static_cast<float>(subOx) + 0.5f) / 2.0f;
                jitter.yPx = 0.5f - (static_cast<float>(subOy) + 0.5f) / 2.0f;
                useExactSubPx = true;
            } else {
                jitter = camera::JitterSample{};
            }
        } else {
            jitter = camera::JitterSample{};
        }
    }

    LARGE_INTEGER cpuStart{};
    QueryPerformanceCounter(&cpuStart);
    double preDxrMs = 0.0;

    auto& tel = core::FrameTelemetry::Instance();
    const bool doTel = tel.EnsureResources(mDevice, mCommandQueue);
    const uint32_t telSlot = doTel ? tel.BeginSpliceSlot(frameIdx, false) : 0u;
    if (doTel) {
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_A2Start);
    }
    // 2b. Track 2 Phase A: GPU-Skin Simple-Mode Actors & Build Per-Frame Dynamic Entity BLAS
    if (submittedLists != nullptr && actorStartIdx <= actorEndIdx) {
        auto& actorCap = dxr::ActorGeometryCapture::Instance();
        if (mPendingResizeResetFrames >= 5u) {
            actorCap.ResetAllCaptures();
            dxr::AccelerationStructureManager::SetActiveGpuActorBlas(0ull, 0u);
            tel.RecordSceneCounts(mActiveTlasInstances, mActiveEmissiveCount, 0u, 0u);
        } else {
            actorCap.Initialize(mDevice);
            const float* prevCamPos = mSimplePtCam.HasPrevFrame() ? mSimplePtCam.PrevCameraPos() : mSimplePtCam.CameraPos();
            const auto actorRes = actorCap.DispatchAndBuildBlas(
                cmdList, submittedLists, actorStartIdx, actorEndIdx, mSimplePtCam.CameraPos(), slotIdx,
                sf.HasActorGbufPipeline(), prevCamPos
            );
            dxr::AccelerationStructureManager::SetActiveGpuActorBlas(actorRes.blasVa, actorRes.triCount);
            tel.RecordSceneCounts(mActiveTlasInstances, mActiveEmissiveCount, actorRes.drawCount, actorRes.triCount);
        }
    } else {
        dxr::AccelerationStructureManager::SetActiveGpuActorBlas(0ull, 0u);
    }
    if (doTel) {
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostActorSkin);
    }

    // 3. Stage 0: Build DXR 1.1 BLAS + TLAS + Emissive Light Grid
    ID3D12Resource* tlas = nullptr;
    if (mPreDxrCb) {
        LARGE_INTEGER p0{}, p1{};
        QueryPerformanceCounter(&p0);
        mPreDxrCb(cmdList, mSimplePtCam);
        QueryPerformanceCounter(&p1);
        if (mQpcFreq.QuadPart > 0) {
            preDxrMs = static_cast<double>(p1.QuadPart - p0.QuadPart) * 1000.0 / static_cast<double>(mQpcFreq.QuadPart);
        }
        std::lock_guard<std::mutex> lock(mMutex);
        tlas = mTlasResource;
    }
    if (doTel) {
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostTlas);
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_A1Start);
    }

    // 4. Stage 1: GPU-Driven 1-Draw Terrain + Actor G-Buffer + Hi-Z into clean 5 semantic MRTs
    //    (Native 4K unjittered on Desktop8GB+; internal scaled res on 4GB low-VRAM tier)
    const camera::JitterSample gbufRenderJitter = useNative4kGbuf ? camera::JitterSample{} : jitter;
    if (!sf.ExecuteFrame(
            cmdList, mSimplePtCam, gbufRenderJitter, frameIdx, slotIdx,
            completedFence, nextFenceVal,
            nullptr, D3D12_RESOURCE_STATE_DEPTH_WRITE, 0u, 0u, camSnap.IsDepthInverted(),
            nullptr, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, nullptr, useSimpleTrans)) {
        return false;
    }

    // Transition SimpleGBufferFrontend's MRTs + Reverse-Z D32F -> SRV
    sf.TransitionGbuffersForRayQuery(cmdList, true);
    if (useNative4kGbuf) {
        mStateTracker->TransitionSimplePreDownsample(cmdList, tlas);
        sf.DispatchDownsampleToScaled(
            cmdList,
            mStateTracker->ScaledColor1(),
            mStateTracker->ScaledColor2(),
            mStateTracker->ScaledColor3(),
            mStateTracker->ScaledColor4(),
            mStateTracker->ScaledDepth(),
            scaledW, scaledH, mSimplePtCam, subOx, subOy, useExactSubPx, slotIdx
        );
        mStateTracker->TransitionPostDownsample(cmdList);
    } else {
        mStateTracker->TransitionSimplePreRayQuery(cmdList, tlas);
    }
    if (doTel) {
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_A1End);
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostTransUnp);
    }

    // 5. Stage 2: Full DXR 1.1 Path Tracer (B0 Light Tree + B1..B3 2-Bounce SHaRC + B4v/B4a/B4b)
    abi::VibrantPtFrameResources execRes{};
    execRes.colortex0    = mStateTracker->ScaledColor0();
    execRes.colortex1    = useNative4kGbuf ? mStateTracker->ScaledColor1() : sf.Colortex1Resource();
    execRes.colortex2    = useNative4kGbuf ? mStateTracker->ScaledColor2() : sf.Colortex2Resource();
    execRes.colortex3    = useNative4kGbuf ? mStateTracker->ScaledColor3() : sf.Colortex3Resource();
    execRes.colortex4    = useNative4kGbuf ? mStateTracker->ScaledColor4() : sf.Colortex4Resource();
    execRes.colortex5    = hdrTarget;
    execRes.depthtex0    = useNative4kGbuf ? mStateTracker->ScaledDepth()  : sf.DepthD32fResource();
    execRes.renderWidth  = scaledW;
    execRes.renderHeight = scaledH;
    execRes.outputWidth  = outW;
    execRes.outputHeight = outH;

    RenderDragonFrontend::Instance().SetCurrentFrameHasForwardSplice(false);
    const uint32_t rqTsBase = telSlot * core::FrameTelemetry::kQueriesPerSlot + 3u;
    mRayQueryCb(
        cmdList, execRes, *mStateTracker, mSimplePtCam, jitter, frameIdx,
        doTel ? tel.QueryHeap() : nullptr, rqTsBase
    );
    if (doTel) tel.MarkQueryRangeWritten(telSlot, core::FrameTelemetry::kQ_PostB0, 7u);

    // 6. Stage 3: RR-free Demodulated SVGF (bypassed when DLSS-RR active) -> DLSS-RR / FSR / XeSS
    mStateTracker->TransitionRenderDragonPreDLSSRR(cmdList);
    if (postSettings.lightingPipeline == 0 &&
        (mStreamline == nullptr || !mStreamline->IsDLSSRRSupported())) {
        g_PtDenoiserPass.Dispatch(
            cmdList, mDevice, execRes, mStateTracker->RoughnessResource(),
            mSimplePtCam, frameIdx, resetHist
        );
    }
    const bool dlssOk = srOff ? false : mStreamline->Evaluate(
        cmdList, execRes,
        mStateTracker->RoughnessResource(),
        mStateTracker->SpecHitDistResource(),
        mStateTracker->SpecAlbedoResource(),
        mSimplePtCam, jitter, frameIdx, resetHist
    );
    if (!dlssOk && scaledW == outW && scaledH == outH) {
        D3D12_RESOURCE_BARRIER toCopy[2]{};
        toCopy[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[0].Transition.pResource   = execRes.colortex0;
        toCopy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        toCopy[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCopy[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[1].Transition.pResource   = hdrTarget;
        toCopy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopy[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cmdList->ResourceBarrier(2u, toCopy);
        cmdList->CopyResource(hdrTarget, execRes.colortex0);
        std::swap(toCopy[0].Transition.StateBefore, toCopy[0].Transition.StateAfter);
        std::swap(toCopy[1].Transition.StateBefore, toCopy[1].Transition.StateAfter);
        cmdList->ResourceBarrier(2u, toCopy);
    }
    if (doTel) tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostDlss);

    // 6.5. Stage C2: Post-DLSS Native-Res Translucent Water / Glass / Ice / Gel / Nether Portal Composite
    const bool hasSimpleTrans = useSimpleTrans && sf.HasTranslucentTargets();
    if (hasSimpleTrans && mTranslucentCb) {
        D3D12_RESOURCE_BARRIER uavHdr{};
        uavHdr.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavHdr.UAV.pResource = hdrTarget;
        cmdList->ResourceBarrier(1u, &uavHdr);
        abi::VibrantPtFrameResources transRes = execRes;
        transRes.colortex5 = hdrTarget;
        transRes.colortex6 = sf.TransC6Resource();
        transRes.colortex7 = sf.TransC7Resource();
        transRes.depthtex0 = sf.TransDepthD32fResource();
        mTranslucentCb(cmdList, transRes, sf.DepthD32fResource());
        cmdList->ResourceBarrier(1u, &uavHdr);
    }
    if (doTel) tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostC2);

    // 7. Stage 4: Sync BedrockLOD Distant Horizon & Run FinalPostPass (AgX/Filmic + Bloom + Style Packs + LOD)
    float ba[28]{};
    GetLiveBiomeAtmosphere(ba);
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    const float frameTimeSec = (mQpcFreq.QuadPart > 0)
        ? static_cast<float>(static_cast<double>(nowQpc.QuadPart - g_PostStartQpc.QuadPart) / static_cast<double>(mQpcFreq.QuadPart))
        : 0.0f;

    BedrockLodOutputsV1 lodOut{};
    if (runLod && interop::InteropHost::Instance().HasProvider()) {
        abi::FrameConstants lodFc{};
        mSimplePtCam.FillFrameConstants(lodFc, camera::JitterSample{}, frameIdx, outW, outH, outW, outH, 0u);
        BedrockLodFrameInputV1 lodIn{};
        lodIn.structSize = sizeof(BedrockLodFrameInputV1);
        lodIn.abiVersion = BEDROCK_MOD_INTEROP_ABI_V2;
        std::memcpy(lodIn.viewMatrix, mSimplePtCam.View(), sizeof(lodIn.viewMatrix));
        std::memcpy(lodIn.projMatrixUnjittered, mSimplePtCam.Proj(), sizeof(lodIn.projMatrixUnjittered));
        std::memcpy(lodIn.cameraPos, mSimplePtCam.CameraPos(), sizeof(lodIn.cameraPos));
        lodIn.nearPlane       = mSimplePtCam.NearPlane();
        lodIn.farPlane        = mSimplePtCam.FarPlane();
        lodIn.fovRadians      = mSimplePtCam.FovRadians();
        lodIn.aspectRatio     = (outH > 0u) ? (static_cast<float>(outW) / static_cast<float>(outH)) : mSimplePtCam.AspectRatio();
        lodIn.depthInverted   = 1u; // Reverse-Z D32F matches mSimplePtCam
        const auto curTel     = core::SettingsStore::Instance().Telemetry();
        lodIn.dimensionId     = curTel.activeDimensionId;
        lodIn.sunDir[0]       = lodFc.sunDir[0];
        lodIn.sunDir[1]       = lodFc.sunDir[1];
        lodIn.sunDir[2]       = lodFc.sunDir[2];
        lodIn.sunRadiance[0]  = lodFc.sunRadiance[0];
        lodIn.sunRadiance[1]  = lodFc.sunRadiance[1];
        lodIn.sunRadiance[2]  = lodFc.sunRadiance[2];
        lodIn.sunElevationSin = lodFc.sunRadiance[3];
        lodIn.skyZenith[0]    = lodFc.skyZenith[0];
        lodIn.skyZenith[1]    = lodFc.skyZenith[1];
        lodIn.skyZenith[2]    = lodFc.skyZenith[2];
        lodIn.rainLevel       = lodFc.skyZenith[3];
        lodIn.skyHorizon[0]   = lodFc.skyHorizon[0];
        lodIn.skyHorizon[1]   = lodFc.skyHorizon[1];
        lodIn.skyHorizon[2]   = lodFc.skyHorizon[2];
        lodIn.fogColor[0]     = lodFc.skyHorizon[0];
        lodIn.fogColor[1]     = lodFc.skyHorizon[1];
        lodIn.fogColor[2]     = lodFc.skyHorizon[2];
        lodIn.timeOfDayNorm   = lodFc.skyHorizon[3];
        lodIn.thunderLevel    = curTel.activeThunderLevel;
        const bool isLowVramLod = postSettings.simulate4GbVram || (interop::InteropHost::Instance().VramTier() != 0u);
        const float maxSimpleStreamBlocks = static_cast<float>((postSettings.rtChunkDistance > 0)
            ? std::clamp(postSettings.rtChunkDistance, 8, 32)
            : (isLowVramLod ? 10 : 18)) * 16.0f;
        lodIn.detectedNativeRenderDistBlocks = std::clamp(
            std::min(interop::InteropHost::Instance().DetectedNativeDistBlocks(), maxSimpleStreamBlocks),
            96.0f, 1024.0f
        );
        lodIn.vramTier        = (postSettings.simulate4GbVram || interop::InteropHost::Instance().VramTier() != 0u) ? 1u : 0u;
        lodIn.preExposure     = 0.31f;
        lodIn.frameIndex      = frameIdx;
        lodIn.frameTimeSec    = frameTimeSec;
        lodIn.bypassToNativeVv = 0u;
        float lodCs[16]{};
        GetLiveCloudShape(lodCs);
        const float windDrift = lodCs[12] * 0.55f;
        lodIn.cloudWindOffsetX    = windDrift;
        lodIn.cloudWindOffsetZ    = windDrift * 0.14f;
        lodIn.cloudScale          = 1.0f;
        lodIn.cloudCoverage       = std::clamp(ba[8], 0.0f, 1.0f);
        lodIn.cloudShadowStrength = postSettings.enableCloudShadows ? postSettings.cloudShadowStrength : 0.0f;
        lodIn.animTimeSec         = frameTimeSec;
        lodIn.biomeHumidity       = std::clamp(ba[24] * 0.5f, 0.0f, 1.0f);
        lodIn.visualFlags         =
            (postSettings.enableCloudShadows        ? BEDROCK_LOD_VFLAG_CLOUD_SHADOWS       : 0u) |
            ((postSettings.renderType == 0)         ? BEDROCK_LOD_VFLAG_DITHER_TRACER       : 0u) |
            (postSettings.enablePhysicalAtmosphere  ? BEDROCK_LOD_VFLAG_PHYSICAL_ATMOSPHERE : 0u) |
            (postSettings.enableValleyMist          ? BEDROCK_LOD_VFLAG_VALLEY_MIST         : 0u) |
            (postSettings.enableAlpenglow           ? BEDROCK_LOD_VFLAG_ALPENGLOW           : 0u) |
            (postSettings.enableLodWaterReflections ? BEDROCK_LOD_VFLAG_WATER_REFLECTIONS   : 0u);
        lodIn.lodRadianceScale    = 0.37f;
        lodIn.nightRadianceScale  = 1.0f;
        lodIn.waterReflExposure   = 1.0f;
        lodIn.cloudAltitudeBlocks = 192.0f;
        interop::InteropHost::Instance().NotifyCameraAndEnv(lodIn);

        BedrockLodRenderContextV1 lodCtx{};
        lodCtx.structSize             = sizeof(BedrockLodRenderContextV1);
        lodCtx.abiVersion             = BEDROCK_MOD_INTEROP_ABI_V1;
        lodCtx.outputWidth            = outW;
        lodCtx.outputHeight           = outH;
        lodCtx.frameIndex             = frameIdx;
        lodCtx.d3d12YDown             = 1u;
        lodCtx.inNativeVvBypass       = 0u;
        lodCtx.nativeOpaqueDepth      = sf.DepthD32fResource();
        lodCtx.nativeTranslucentDepth = hasSimpleTrans ? sf.TransDepthD32fResource() : sf.DepthD32fResource();
        interop::InteropHost::Instance().RecordLodPasses(mDevice, cmdList, lodCtx, lodOut);
    }

    // Live Tier-2 Style Pack PSO hot-swap (vibrantpt_core vs dithertracer vs custom packs)
    {
        for (auto it = mRetiredStylePsos.begin(); it != mRetiredStylePsos.end(); ) {
            if (it->second <= 1u) it = mRetiredStylePsos.erase(it);
            else { --it->second; ++it; }
        }
        auto& spm = style::StylePackManager::Instance();
        const uint64_t curGen = spm.ShaderGeneration();
        if (curGen != mAppliedStyleShaderGen) {
            mAppliedStyleShaderGen = curGen;
            if (mActiveStyleFinalPostPso) {
                mRetiredStylePsos.emplace_back(std::move(mActiveStyleFinalPostPso), 4u);
            }
            const auto bc = spm.GetShaderBytecode(style::StyleShaderSlot::FinalPost);
            if (!bc.empty() && g_FinalPostPass.RootSignature() != nullptr) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = g_FinalPostPass.RootSignature();
                pd.CS             = { bc.data(), bc.size() };
                if (FAILED(mDevice->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mActiveStyleFinalPostPso)))) {
                    mActiveStyleFinalPostPso.Reset();
                }
            }
            g_FinalPostPass.SetStyleOverridePso(mActiveStyleFinalPostPso.Get());
        }
    }

    if (doTel) tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostGlass);
    abi::VibrantPtFrameResources postRes = execRes;
    postRes.colortex5 = mRdOutputLdr.Get();
    if (hasSimpleTrans) {
        postRes.colortex6 = sf.TransC6Resource();
        postRes.colortex7 = sf.TransC7Resource();
    }
    g_FinalPostPass.Dispatch(
        cmdList, postRes, execRes.colortex0, true, mSimplePtCam, postSettings,
        core::SettingsStore::Instance().EyeMedium(), frameTimeSec,
        ba[26], ba[27], mStateTracker->SpecAlbedoResource(), nullptr, nullptr, jitter,
        sf.Colortex1Resource(), sf.DepthD32fResource(),
        lodOut.hasValidOutput ? &lodOut : nullptr,
        mStateTracker->CurrVolumetricResource(),
        nullptr,
        true /*nativeAlbedoIsLinear*/
    );
    if (doTel) tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_PostFinalPost);

    // 8. Stage 5: World-Space Entity Relighting + Translucent Composite onto mRdOutputLdr, then Blit onto Mojang SimpleColor
    if (doTel) tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_BStart);
    bool entitiesRelit = false;
    if (mSimpleEntityRelightCb && sf.DepthD32fResource() != nullptr) {
        // Transition Mojang simpleColor & simpleDepth to NON_PIXEL_SHADER_RESOURCE for compute relighting
        // (sf.DepthD32fResource() is already in NON_PIXEL_SHADER_RESOURCE from Stage 2..4!)
        D3D12_RESOURCE_BARRIER relPre[3]{};
        uint32_t rpn = 0u;
        relPre[rpn].Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        relPre[rpn].UAV.pResource = mRdOutputLdr.Get();
        ++rpn;
        if (curColorState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            relPre[rpn].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            relPre[rpn].Transition.pResource   = targets.simpleColor;
            relPre[rpn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            relPre[rpn].Transition.StateBefore = curColorState;
            relPre[rpn].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ++rpn;
        }
        if (curDepthState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            relPre[rpn].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            relPre[rpn].Transition.pResource   = targets.simpleDepth;
            relPre[rpn].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            relPre[rpn].Transition.StateBefore = curDepthState;
            relPre[rpn].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ++rpn;
        }
        cmdList->ResourceBarrier(rpn, relPre);

        entitiesRelit = mSimpleEntityRelightCb(
            cmdList,
            mRdOutputLdr.Get(),
            targets.simpleColor, targets.simpleColorFmt,
            targets.simpleDepth,
            sf.DepthD32fResource(),
            camSnap.IsDepthInverted(),
            hasSimpleTrans ? sf.TransDepthD32fResource() : nullptr,
            hasSimpleTrans ? sf.TransC6Resource()        : nullptr,
            hasSimpleTrans ? sf.TransC7Resource()        : nullptr
        );

        // Restore Mojang simpleColor & simpleDepth before CompositeFinalLdrToSimple
        D3D12_RESOURCE_BARRIER relPost[3]{};
        uint32_t rqn = 0u;
        relPost[rqn].Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        relPost[rqn].UAV.pResource = mRdOutputLdr.Get();
        ++rqn;
        for (uint32_t bi = 1u; bi < rpn; ++bi) {
            relPost[rqn] = relPre[bi];
            std::swap(relPost[rqn].Transition.StateBefore, relPost[rqn].Transition.StateAfter);
            ++rqn;
        }
        cmdList->ResourceBarrier(rqn, relPost);
    }

    sf.TransitionGbuffersForRayQuery(cmdList, false);
    const bool compOk = sf.CompositeFinalLdrToSimple(
        cmdList, slotIdx,
        mRdOutputLdr.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        targets.simpleColor, targets.simpleColorFmt, curColorState,
        targets.simpleDepth, curDepthState,
        mSimplePtCam, camSnap.IsDepthInverted(),
        entitiesRelit
    );
    if (doTel) {
        tel.WriteTimestamp(cmdList, telSlot, core::FrameTelemetry::kQ_BEnd);
        tel.ResolveSlice(cmdList, telSlot, 0u, core::FrameTelemetry::kQueriesPerSlot);
    }

    // One-shot zero-overhead center-pixel probe (reads 1x1 pixel of color textures mColortex1 & mRdOutputLdr only;
    // never sub-box CopyTextureRegion on depth-stencil textures which is illegal on D3D12!).
    {
        static Microsoft::WRL::ComPtr<ID3D12Resource> sProbeRb;
        static uint64_t sProbeFence = 0ull;
        static uint32_t sProbeState = 0u; // 0=idle, 1=recorded, 2=done
        const auto gStatsProbe = sf.GpuTerrain().Stats();
        if (sProbeState == 1u && sProbeRb && completedFence >= sProbeFence) {
            void* p = nullptr;
            D3D12_RANGE rr{ 0u, 512u };
            if (SUCCEEDED(sProbeRb->Map(0u, &rr, &p)) && p != nullptr) {
                const auto* b = static_cast<const uint8_t*>(p);
                const uint8_t c1r = b[0u], c1g = b[1u], c1b = b[2u], c1a = b[3u];
                const uint8_t lr  = b[256u], lg = b[257u], lb = b[258u], la = b[259u];
                D3D12_RANGE nr{ 0u, 0u };
                sProbeRb->Unmap(0u, &nr);
                char prb[256]{};
                std::snprintf(
                    prb, sizeof(prb),
                    "[PHASE5C_PROBE] center c1=(%u,%u,%u,f=0x%02X) ldr=(%u,%u,%u,%u) compOk=%d subchunks=%u quads=%u",
                    c1r, c1g, c1b, c1a, lr, lg, lb, la, compOk ? 1 : 0, gStatsProbe.activeSubchunks, gStatsProbe.usedQuads
                );
                WriteCalibrationLine(prb);
                LogInfoLine(prb);
            }
            sProbeRb.Reset();
            sProbeState = 2u;
        } else if (sProbeState == 0u && compOk && gStatsProbe.activeSubchunks >= 32u &&
                   sf.Colortex1Resource() != nullptr && mRdOutputLdr != nullptr) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rbd{};
            rbd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
            rbd.Width            = 512ull;
            rbd.Height           = 1u;
            rbd.DepthOrArraySize = 1u;
            rbd.MipLevels        = 1u;
            rbd.SampleDesc.Count = 1u;
            rbd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(mDevice->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(sProbeRb.ReleaseAndGetAddressOf())))) {
                D3D12_RESOURCE_BARRIER pb[2]{};
                auto mkB = [&](uint32_t idx, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                    pb[idx].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    pb[idx].Transition.pResource   = r;
                    pb[idx].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    pb[idx].Transition.StateBefore = a;
                    pb[idx].Transition.StateAfter  = b;
                };
                mkB(0u, sf.Colortex1Resource(), D3D12_RESOURCE_STATE_RENDER_TARGET,    D3D12_RESOURCE_STATE_COPY_SOURCE);
                mkB(1u, mRdOutputLdr.Get(),     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                cmdList->ResourceBarrier(2u, pb);

                auto copy1px = [&](ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t px, uint32_t py, uint64_t rbOff) {
                    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                    dstLoc.pResource                          = sProbeRb.Get();
                    dstLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    dstLoc.PlacedFootprint.Offset             = rbOff;
                    dstLoc.PlacedFootprint.Footprint.Format   = fmt;
                    dstLoc.PlacedFootprint.Footprint.Width    = 1u;
                    dstLoc.PlacedFootprint.Footprint.Height   = 1u;
                    dstLoc.PlacedFootprint.Footprint.Depth    = 1u;
                    dstLoc.PlacedFootprint.Footprint.RowPitch = 256u;
                    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                    srcLoc.pResource        = src;
                    srcLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    srcLoc.SubresourceIndex = 0u;
                    D3D12_BOX box{ px, py, 0u, px + 1u, py + 1u, 1u };
                    cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, &box);
                };
                copy1px(sf.Colortex1Resource(), DXGI_FORMAT_R8G8B8A8_UNORM, scaledW / 2u, scaledH / 2u, 0ull);
                copy1px(mRdOutputLdr.Get(),     DXGI_FORMAT_R8G8B8A8_UNORM, outW / 2u,    outH / 2u,    256ull);

                for (uint32_t i = 0u; i < 2u; ++i) {
                    std::swap(pb[i].Transition.StateBefore, pb[i].Transition.StateAfter);
                }
                cmdList->ResourceBarrier(2u, pb);
                sProbeFence = nextFenceVal;
                sProbeState = 1u;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mPendingResizeResetFrames > 0u) {
            --mPendingResizeResetFrames;
        }
        SetResizeResetFramesRemaining(mPendingResizeResetFrames);
    }
    mStateTracker->AdvanceRenderDragonPingPong();
    mSimplePtCam.CommitExecutedFrame();

    LARGE_INTEGER cpuEnd{};
    QueryPerformanceCounter(&cpuEnd);
    const double dxrCpuMs = (mQpcFreq.QuadPart > 0)
        ? (static_cast<double>(cpuEnd.QuadPart - cpuStart.QuadPart) * 1000.0 / static_cast<double>(mQpcFreq.QuadPart))
        : 0.0;
    tel.RecordCpuTimings(preDxrMs, dxrCpuMs, 0.0);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mLastCpuPreDxrMs = preDxrMs;
        mLastCpuDxrMs    = dxrCpuMs;
        mLastDlssOk      = dlssOk;
    }

    static bool sLoggedSimplePt = false;
    static bool sLoggedSimpleTerrainPop = false;
    const auto gStats = sf.GpuTerrain().Stats();
    if (compOk && (!sLoggedSimplePt || (!sLoggedSimpleTerrainPop && gStats.activeSubchunks >= 16u))) {
        sLoggedSimplePt = true;
        if (gStats.activeSubchunks >= 16u) sLoggedSimpleTerrainPop = true;
        char ptb[288]{};
        std::snprintf(
            ptb, sizeof(ptb),
            "[PHASE5C_SIMPLE_PT] Active! Simple-mode DXR Path Tracing + DLSS-RR (%ux%u -> %ux%u, msaa=%u, dlss=%d, lod=%d, subchunks=%u, quads=%u)",
            scaledW, scaledH, outW, outH, targets.simpleSampleCount, dlssOk ? 1 : 0, lodOut.hasValidOutput ? 1 : 0,
            gStats.activeSubchunks, gStats.usedQuads
        );
        WriteCalibrationLine(ptb);
        LogInfoLine(ptb);
    }
    return compOk;
}


} // namespace vibrantpt::hook
