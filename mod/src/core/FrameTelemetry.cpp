#include "core/FrameTelemetry.h"
#include "core/AsyncLogger.h"
#include "core/LogDir.h"
#include "overlay/ImGuiOverlay.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vibrantpt::core {

namespace {

std::mutex                              g_VramAdapterMutex;
Microsoft::WRL::ComPtr<IDXGIAdapter3>   g_CachedVramAdapter;
LUID                                    g_CachedVramLuid{};

double DeltaMs(UINT64 tStart, UINT64 tEnd, double invFreqMs) noexcept {
    if (tStart == 0ull || tEnd == 0ull || tEnd <= tStart) return 0.0;
    const double ms = static_cast<double>(tEnd - tStart) * invFreqMs;
    return (ms >= 0.0 && ms < 1000.0) ? ms : 0.0;
}

} // namespace

FrameTelemetry& FrameTelemetry::Instance() noexcept {
    static FrameTelemetry* sInstance = new FrameTelemetry();
    return *sInstance;
}

void FrameTelemetry::ReleaseCachedVramAdapter() noexcept {
    std::lock_guard<std::mutex> lock(g_VramAdapterMutex);
    g_CachedVramAdapter.Reset();
    g_CachedVramLuid = {};
}

void FrameTelemetry::QueryLocalVramMb(ID3D12Device* dev, uint32_t& outUsedMb, uint32_t& outBudgetMb) noexcept {
    outUsedMb = 0u;
    outBudgetMb = 0u;
    if (dev == nullptr) return;
    std::lock_guard<std::mutex> lock(g_VramAdapterMutex);
    const LUID luid = dev->GetAdapterLuid();
    if (!g_CachedVramAdapter ||
        g_CachedVramLuid.LowPart != luid.LowPart ||
        g_CachedVramLuid.HighPart != luid.HighPart) {
        g_CachedVramAdapter.Reset();
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
            if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter1)))) {
                adapter1.As(&g_CachedVramAdapter);
                g_CachedVramLuid = luid;
            }
        }
    }
    if (g_CachedVramAdapter) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(g_CachedVramAdapter->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            outUsedMb = static_cast<uint32_t>(info.CurrentUsage / (1024ull * 1024ull));
            outBudgetMb = static_cast<uint32_t>(info.Budget / (1024ull * 1024ull));
        }
    }
}

bool FrameTelemetry::EnsureResources(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept {
    if (mTimestampHeap && mTimestampReadback && mGpuTimestampFreq > 0ull) return true;
    if (device == nullptr || queue == nullptr) return false;

    if (mQpcFreq.QuadPart == 0) {
        ::QueryPerformanceFrequency(&mQpcFreq);
    }

    if (FAILED(queue->GetTimestampFrequency(&mGpuTimestampFreq)) || mGpuTimestampFreq == 0ull) {
        return false;
    }

    D3D12_QUERY_HEAP_DESC qh{};
    qh.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = kTotalQueries;
    if (FAILED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&mTimestampHeap)))) {
        return false;
    }

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = static_cast<UINT64>(kTotalQueries) * sizeof(UINT64);
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&mTimestampReadback)))) {
        mTimestampHeap.Reset();
        return false;
    }

    std::memset(mSlotExecuted, 0, sizeof(mSlotExecuted));
    std::memset(mSlotHasFwdSplice, 0, sizeof(mSlotHasFwdSplice));
    std::memset(mSlotFrameIdx, 0, sizeof(mSlotFrameIdx));
    std::memset(mSlotQueryMask, 0, sizeof(mSlotQueryMask));
    return true;
}

void FrameTelemetry::ReleaseResources() noexcept {
    FlushPeriodicPerfLog("VPT_PERF_FINAL");
    mTimestampReadback.Reset();
    mTimestampHeap.Reset();
    mGpuTimestampFreq = 0ull;
    std::memset(mSlotExecuted, 0, sizeof(mSlotExecuted));
    std::memset(mSlotHasFwdSplice, 0, sizeof(mSlotHasFwdSplice));
    std::memset(mSlotFrameIdx, 0, sizeof(mSlotFrameIdx));
    std::memset(mSlotQueryMask, 0, sizeof(mSlotQueryMask));
    ReleaseCachedVramAdapter();
}

void FrameTelemetry::LogHardwareAndSettingsIfNeeded(
    ID3D12Device* device,
    uint32_t      renderW,
    uint32_t      renderH,
    uint32_t      outW,
    uint32_t      outH
) noexcept {
    if (!mHwLogged && device != nullptr) {
        mHwLogged = true;
        char gpuName[128]{ "Unknown" };
        uint32_t dedVramMb = 0u, sharedSysMb = 0u, budgMb = 0u, usedMb = 0u;
        uint32_t venId = 0u, devId = 0u;
        {
            std::lock_guard<std::mutex> lock(g_VramAdapterMutex);
            const LUID luid = device->GetAdapterLuid();
            if (!g_CachedVramAdapter ||
                g_CachedVramLuid.LowPart != luid.LowPart ||
                g_CachedVramLuid.HighPart != luid.HighPart) {
                g_CachedVramAdapter.Reset();
                Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
                if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
                    if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter1)))) {
                        adapter1.As(&g_CachedVramAdapter);
                        g_CachedVramLuid = luid;
                    }
                }
            }
            if (g_CachedVramAdapter) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(g_CachedVramAdapter->GetDesc1(&desc))) {
                    ::WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, gpuName, static_cast<int>(sizeof(gpuName)), nullptr, nullptr);
                    dedVramMb   = static_cast<uint32_t>(desc.DedicatedVideoMemory / (1024ull * 1024ull));
                    sharedSysMb = static_cast<uint32_t>(desc.SharedSystemMemory / (1024ull * 1024ull));
                    venId       = desc.VendorId;
                    devId       = desc.DeviceId;
                }
                DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                if (SUCCEEDED(g_CachedVramAdapter->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                    usedMb = static_cast<uint32_t>(vmi.CurrentUsage / (1024ull * 1024ull));
                    budgMb = static_cast<uint32_t>(vmi.Budget / (1024ull * 1024ull));
                }
            }
        }
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        uint32_t ramTotalMb = 0u, ramAvailMb = 0u;
        if (::GlobalMemoryStatusEx(&ms)) {
            ramTotalMb = static_cast<uint32_t>(ms.ullTotalPhys / (1024ull * 1024ull));
            ramAvailMb = static_cast<uint32_t>(ms.ullAvailPhys / (1024ull * 1024ull));
        }
        const auto s = SettingsStore::Instance().Snapshot();
        const bool isHandheld = (venId == 0x1002u && (devId == 0x1435u || devId == 0x163Fu)) ||
                                (std::strstr(gpuName, "Custom GPU 0405") != nullptr) ||
                                (std::strstr(gpuName, "Custom GPU 0932") != nullptr) ||
                                (std::strstr(gpuName, "VANGOGH") != nullptr) ||
                                (std::strstr(gpuName, "VanGogh") != nullptr) ||
                                (std::strstr(gpuName, "Sephiroth") != nullptr);
        const bool isLowVram = s.simulate4GbVram || isHandheld || (budgMb > 0u && budgMb <= 5120u);
        char hwBuf[512]{};
        std::snprintf(
            hwBuf, sizeof(hwBuf),
            "[VPT_HW] gpu=\"%s\" ven=0x%04X dev=0x%04X dedVram=%uMB vram=%u/%uMB sharedSys=%uMB ramAvail=%u/%uMB cpuCores=%u tier=%s",
            gpuName, venId, devId, dedVramMb, usedMb, budgMb, sharedSysMb, ramAvailMb, ramTotalMb,
            static_cast<unsigned>(si.dwNumberOfProcessors),
            isHandheld ? "Handheld15W" : (isLowVram ? "LowVram4GB" : "Desktop8GB+")
        );
        AsyncLogger::Instance().LogCalibration(hwBuf);
    }

    const uint64_t rev = SettingsStore::Instance().Revision();
    const uint32_t resSig = (renderW & 0xFFFFu) ^ ((renderH & 0xFFFFu) << 16u) ^ ((outW & 0xFFFFu) * 31u) ^ ((outH & 0xFFFFu) * 131u);
    if (rev != mLastLoggedSettingsRev || (renderW > 0u && resSig != mLastLoggedResSig)) {
        mLastLoggedSettingsRev = rev;
        if (renderW > 0u) mLastLoggedResSig = resSig;
        const auto s = SettingsStore::Instance().Snapshot();
        const int preset = MatchQualityPreset(s);
        char sBuf[512]{};
        std::snprintf(
            sBuf, sizeof(sBuf),
            "[VPT_SETTINGS] preset=%d pipe=%d dlss=%d(rr=%d,pre=%d) res=%ux%u->%ux%u halfGi=%d di=%d vol=%d refl=%d sharc=%d bloom=%d postAa=%d vsyncOff=%d maxLat=%d reflex=%d lodEdge=%d sim4gb=%d",
            preset, s.lightingPipeline, s.dlssMode, s.enableDlssRr ? 1 : 0, s.dlssRrPreset,
            renderW, renderH, outW, outH,
            s.halfRateGi ? 1 : 0, s.directLightSamples, s.volumetricQuality, s.reflectionQuality,
            s.sharcUpdateRate, s.bloomQuality, s.postAaMode, s.unlockVsync ? 1 : 0, s.maxFrameLatency,
            s.reflexMode, s.lodEdgeDecontaminate ? 1 : 0, s.simulate4GbVram ? 1 : 0
        );
        AsyncLogger::Instance().LogCalibration(sBuf);
    }
}

void FrameTelemetry::FlushPeriodicPerfLog(const char* tag) noexcept {
    if (mPerfWin.frames < 10u) {
        mPerfWin = {};
        return;
    }
    const double invN = 1.0 / static_cast<double>(mPerfWin.frames);
    const double avgPres   = mPerfWin.presentMs * invN;
    const double avgFps    = (avgPres > 0.05) ? (1000.0 / avgPres) : 0.0;
    const double avgVptGpu = mPerfWin.totalVptGpuMs * invN;
    const double avgUnp    = mPerfWin.unpackMs * invN;
    const double avgSkin   = mPerfWin.actorSkinMs * invN;
    const double avgTlas   = mPerfWin.tlasMs * invN;
    const double avgTrUnp  = mPerfWin.transUnpackMs * invN;
    const double avgB0     = mPerfWin.b0Ms * invN;
    const double avgB1     = mPerfWin.b1VisMs * invN;
    const double avgB2     = mPerfWin.b2TraceMs * invN;
    const double avgB3     = mPerfWin.b3ResMs * invN;
    const double avgB4v    = mPerfWin.b4vMs * invN;
    const double avgB4a    = mPerfWin.b4aMs * invN;
    const double avgB4b    = mPerfWin.b4bMs * invN;
    const double avgDlss   = mPerfWin.dlssMs * invN;
    const double avgC2     = mPerfWin.c2TransMs * invN;
    const double avgBlit   = mPerfWin.hdrBlitMs * invN;
    const double avgGlass  = mPerfWin.glassMs * invN;
    const double avgPost   = mPerfWin.postMs * invN;
    const double avgPrehud = mPerfWin.prehudMs * invN;
    const double avgMojPre = mPerfWin.mojangPreMs * invN;
    const double avgMojMid = mPerfWin.mojangMidMs * invN;
    const double avgMojFwd = mPerfWin.mojangFwdMs * invN;
    const double avgMojPst = mPerfWin.mojangPostMs * invN;
    const double avgWait   = mPerfWin.presentWaitMs * invN;
    const double avgCpuPre = mPerfWin.cpuPreDxrMs * invN;
    const double avgCpuDxr = mPerfWin.cpuDxrMs * invN;
    const double avgCpuPrs = mPerfWin.cpuPresentMs * invN;
    const double avgCpuStr = mPerfWin.streamerMs * invN;
    const double avgCpuRfx = mPerfWin.cpuReflexMs * invN;
    const double avgCpuHk  = mPerfWin.cpuHooksMs * invN;
    const double avgCpuGm  = mPerfWin.cpuGameLogicMs * invN;

    // Compute P50/P95/P99 and 1%-low FPS from rolling 240-frame history
    double p50 = avgPres, p95 = avgPres, p99 = avgPres, onePctLow = avgFps;
    {
        std::array<float, kHistorySize> sorted{};
        uint32_t hCount = 0u;
        {
            std::lock_guard<std::mutex> lock(mHistoryMutex);
            hCount = mHistory.count;
            if (hCount >= 4u) {
                std::copy_n(mHistory.presentMs.begin(), hCount, sorted.begin());
            }
        }
        if (hCount >= 4u) {
            std::sort(sorted.begin(), sorted.begin() + hCount);
            p50 = sorted[(hCount * 50u) / 100u];
            p95 = sorted[std::min(hCount - 1u, (hCount * 95u) / 100u)];
            p99 = sorted[std::min(hCount - 1u, (hCount * 99u) / 100u)];
            onePctLow = (p99 > 0.05) ? (1000.0 / p99) : 0.0;
        }
    }

    // Auto-classify primary bottleneck for instant first-try triage
    const double avgMojAll = avgMojPre + avgMojMid + avgMojFwd + avgMojPst;
    const double avgGpuAll = avgVptGpu + avgMojAll;
    const char* bottleneck = "BALANCED";
    if (avgWait > avgGpuAll * 0.45 && avgWait > 4.0) {
        bottleneck = (avgCpuGm > 8.0) ? "CPU_OR_VSYNC_WAIT" : "PACING_VSYNC_OR_CPU_WAIT";
    } else if (avgCpuStr > 4.0 || avgCpuDxr > 6.0 || avgCpuPre > 6.0) {
        bottleneck = (avgCpuStr >= avgCpuDxr && avgCpuStr >= avgCpuPre) ? "CPU:Streamer" : "CPU:DxrSubmit";
    } else {
        struct StageCost { const char* name; double ms; };
        const StageCost stages[] = {
            { "GPU:b4a_Direct",    avgB4a },
            { "GPU:b4b_IndSpec",   avgB4b },
            { "GPU:DLSS_RR",       avgDlss },
            { "GPU:b2_SharcTrace", avgB2 },
            { "GPU:b3_SharcRes",   avgB3 },
            { "GPU:b4v_Volum",     avgB4v },
            { "GPU:FinalPost",     avgPost },
            { "GPU:TLAS_BLAS",     avgTlas + avgSkin },
            { "GPU:b0_LightTree",  avgB0 },
            { "GPU:b1_SharcVis",   avgB1 },
            { "GPU:C2_Transl",     avgC2 + avgGlass },
            { "GPU:Mojang+LOD",    avgMojAll },
        };
        double bestMs = 0.0;
        for (const auto& st : stages) {
            if (st.ms > bestMs) {
                bestMs = st.ms;
                bottleneck = st.name;
            }
        }
    }

    const bool isLowPowerWin = (p50 >= 80.0) || (avgPres >= 80.0 && avgCpuRfx < 0.05 && avgVptGpu < 8.0);
    const char* effTag = (tag != nullptr) ? tag : "VPT_PERF";
    if (isLowPowerWin && std::strcmp(effTag, "VPT_PERF") == 0) {
        effTag = "VPT_PERF_IDLE";
    }
    char line[1024]{};
    std::snprintf(
        line, sizeof(line),
        "[%s] n=%u fps=%.1f(1%%=%.1f) pres=%.2f(p50=%.2f p95=%.2f p99=%.2f max=%.1f h33=%u h50=%u) "
        "BOTTLENECK=%s | gpuTotal=%.2f vpt=%.2f(unp=%.2f skin=%.2f tlas=%.2f tUnp=%.2f b0=%.2f b1=%.2f b2=%.2f b3=%.2f b4v=%.2f b4a=%.2f b4b=%.2f dlss=%.2f c2=%.2f blit=%.2f gls=%.2f post=%.2f hud=%.2f) "
        "moj=%.2f(pre=%.2f mid=%.2f fwd=%.2f pst=%.2f) wait=%.2f | "
        "cpu(pre=%.2f dxr=%.2f prs=%.2f str=%.2f rfx=%.2f hk=%.2f gm=%.2f) | "
        "vram=%u/%uMB res=%ux%u->%ux%u scene(tlas=%u emit=%u actD=%u actT=%u)",
        effTag,
        mPerfWin.frames, avgFps, onePctLow, avgPres, p50, p95, p99, mPerfWin.maxPresentMs,
        mPerfWin.hitches33, mPerfWin.hitches50, bottleneck,
        avgGpuAll, avgVptGpu,
        avgUnp, avgSkin, avgTlas, avgTrUnp, avgB0, avgB1, avgB2, avgB3, avgB4v, avgB4a, avgB4b,
        avgDlss, avgC2, avgBlit, avgGlass, avgPost, avgPrehud,
        avgMojAll, avgMojPre, avgMojMid, avgMojFwd, avgMojPst, avgWait,
        avgCpuPre, avgCpuDxr, avgCpuPrs, avgCpuStr, avgCpuRfx, avgCpuHk, avgCpuGm,
        mPerfWin.lastVramUsed, mPerfWin.lastVramBudg,
        mPerfWin.lastRw, mPerfWin.lastRh, mPerfWin.lastOw, mPerfWin.lastOh,
        mPerfWin.lastTlas, mPerfWin.lastEmit, mPerfWin.lastActDraws, mPerfWin.lastActTris
    );
    AsyncLogger::Instance().LogCalibration(line);
    mPerfWin = {};
}

uint32_t FrameTelemetry::BeginSpliceSlot(uint32_t frameIdx, bool hasForwardSplice) noexcept {
    const uint32_t slot = mWriteCursor % kTimestampRingSlots;
    mWriteCursor = (mWriteCursor + 1u) % kTimestampRingSlots;
    mSlotExecuted[slot] = true;
    mSlotHasFwdSplice[slot] = hasForwardSplice;
    mSlotFrameIdx[slot] = frameIdx;
    mSlotQueryMask[slot] = 0u;
    return slot;
}

void FrameTelemetry::WriteTimestamp(ID3D12GraphicsCommandList* cmdList, uint32_t slot, uint32_t queryIdx) noexcept {
    if (!mTimestampHeap || cmdList == nullptr || slot >= kTimestampRingSlots || queryIdx >= kQueriesPerSlot) return;
    mSlotQueryMask[slot] |= (1u << queryIdx);
    cmdList->EndQuery(mTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * kQueriesPerSlot + queryIdx);
}

void FrameTelemetry::MarkQueryRangeWritten(uint32_t slot, uint32_t startQuery, uint32_t count) noexcept {
    if (!mTimestampHeap || slot >= kTimestampRingSlots || startQuery >= kQueriesPerSlot) return;
    const uint32_t endQ = std::min(startQuery + count, kQueriesPerSlot);
    for (uint32_t q = startQuery; q < endQ; ++q) {
        mSlotQueryMask[slot] |= (1u << q);
    }
}

void FrameTelemetry::ResolveSlice(ID3D12GraphicsCommandList* cmdList, uint32_t slot, uint32_t startQuery, uint32_t count) noexcept {
    if (!mTimestampHeap || !mTimestampReadback || cmdList == nullptr) return;
    if (slot >= kTimestampRingSlots || startQuery + count > kQueriesPerSlot) return;
    const uint32_t baseIdx = slot * kQueriesPerSlot + startQuery;
    cmdList->ResolveQueryData(
        mTimestampHeap.Get(),
        D3D12_QUERY_TYPE_TIMESTAMP,
        baseIdx,
        count,
        mTimestampReadback.Get(),
        static_cast<UINT64>(baseIdx) * sizeof(UINT64)
    );
}

void FrameTelemetry::ResetPerFrameCpuTimers() noexcept {
    mLastCpuPreDxrMs  = 0.0;
    mLastCpuDxrMs     = 0.0;
    mLastCpuPresentMs = 0.0;
    mLastCpuReflexMs  = 0.0;
    mLastStreamerMs.store(0.0, std::memory_order_relaxed);
    mCpuHookQpcTicks.store(0, std::memory_order_relaxed);
}

void FrameTelemetry::RecordCpuTimings(double preDxrMs, double dxrMs, double presentMs) noexcept {
    mLastCpuPreDxrMs  = preDxrMs;
    mLastCpuDxrMs     = dxrMs;
    mLastCpuPresentMs = presentMs;
}

void FrameTelemetry::RecordStreamerMs(double ms) noexcept {
    mLastStreamerMs.store(ms, std::memory_order_relaxed);
}

void FrameTelemetry::RecordSceneCounts(uint32_t tlasInst, uint32_t emitters, uint32_t actorDraws, uint32_t actorTris) noexcept {
    mTlasInstances.store(tlasInst, std::memory_order_relaxed);
    mActiveEmitters.store(emitters, std::memory_order_relaxed);
    if (actorDraws != 0xFFFFFFFFu) {
        mActorDraws.store(actorDraws, std::memory_order_relaxed);
    }
    if (actorTris != 0xFFFFFFFFu) {
        mActorTris.store(actorTris, std::memory_order_relaxed);
    }
}

void FrameTelemetry::StartBenchmark(uint32_t targetFrames, const std::string& csvPath) noexcept {
    StartBenchCaptureDelayed(targetFrames, 0.0f, csvPath);
}

void FrameTelemetry::StartBenchCaptureDelayed(uint32_t frameCount, float delaySec, const std::string& csvPath) noexcept {
    if (mQpcFreq.QuadPart == 0) {
        ::QueryPerformanceFrequency(&mQpcFreq);
    }
    mBenchTargetFrames = (frameCount > 0u) ? frameCount : 600u;
    if (!csvPath.empty()) {
        mBenchCsvPath = csvPath;
    } else {
        char logDir[MAX_PATH]{};
        DWORD n = GetLogDirA(MAX_PATH, logDir);
        mBenchCsvPath = (n > 0u) ? (std::string(logDir, n) + "vibrantpt_bench.csv") : "vibrantpt_bench.csv";
    }
    mBenchRows.clear();
    mBenchRows.reserve(mBenchTargetFrames);
    mBenchDelaySec = (delaySec > 0.0f) ? static_cast<double>(delaySec) : 0.0;
    ::QueryPerformanceCounter(&mBenchDelayStartQpc);
    mBenchDelayRemainingSec.store(static_cast<float>(mBenchDelaySec), std::memory_order_relaxed);
    mBenchCapturedCount.store(0u, std::memory_order_relaxed);
    mBenchTargetAtomic.store(mBenchTargetFrames, std::memory_order_relaxed);
    mBenchCapturingAtomic.store(mBenchDelaySec <= 0.0, std::memory_order_relaxed);
    mBenchCompletedAtomic.store(false, std::memory_order_relaxed);
    mBenchActive = true;
}

void FrameTelemetry::FlushBenchmarkCsv() noexcept {
    if (mBenchRows.empty() || mBenchCsvPath.empty()) return;
    std::string csv;
    csv.reserve(mBenchRows.size() * 220u + 512u);
    csv += "frame,present_ms,total_vpt_gpu_ms,unpack_ms,actor_skin_ms,tlas_ms,trans_unpack_ms,"
           "b0_ms,b1_b3_ms,b4v_ms,b4a_ms,b4b_ms,rayquery_ms,dlss_rr_ms,c2_trans_ms,"
           "hdr_blit_ms,glass_ms,post_ms,prehud_ms,mojang_pre_ms,mojang_mid_ms,mojang_fwd_ms,mojang_post_ms,present_wait_ms,"
           "cpu_predxr_ms,cpu_dxr_ms,cpu_present_ms,cpu_streamer_ms,cpu_reflex_ms,cpu_hooks_ms,cpu_gamelogic_ms,"
           "tlas_instances,active_emitters,actor_draws,actor_tris,"
           "vram_used_mb,vram_budget_mb,render_w,render_h,out_w,out_h,render_type\n";
    char line[512]{};
    for (const auto& r : mBenchRows) {
        const int len = std::snprintf(
            line, sizeof(line),
            "%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
            "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
            "%.3f,%.3f,%.3f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d\n",
            r.frame, r.presentMs, r.totalVptGpuMs, r.unpackMs, r.actorSkinMs, r.tlasMs, r.transUnpackMs,
            r.b0Ms, r.b1B3Ms, r.b4vMs, r.b4aMs, r.b4bMs, r.rayqueryMs, r.dlssRrMs, r.c2TransMs,
            r.hdrBlitMs, r.glassMs, r.postMs, r.prehudMs, r.mojangPreMs, r.mojangMidMs, r.mojangFwdMs, r.mojangPostMs, r.presentWaitMs,
            r.cpuPreDxrMs, r.cpuDxrMs, r.cpuPresentMs, r.cpuStreamerMs, r.cpuReflexMs, r.cpuHooksMs, r.cpuGameLogicMs,
            r.tlasInstances, r.activeEmitters, r.actorDraws, r.actorTris,
            r.vramUsedMb, r.vramBudgetMb, r.renderW, r.renderH, r.outW, r.outH, r.renderType
        );
        if (len > 0) {
            csv.append(line, static_cast<size_t>(len));
        }
    }
    AsyncLogger::Instance().EnqueueOverwrite(mBenchCsvPath, std::move(csv));
    AsyncLogger::Instance().FlushNow();
    mBenchRows.clear();
    mBenchActive = false;
    mBenchDelaySec = 0.0;
    mBenchDelayRemainingSec.store(0.0f, std::memory_order_relaxed);
    mBenchCapturedCount.store(0u, std::memory_order_relaxed);
    mBenchCapturingAtomic.store(false, std::memory_order_relaxed);
    mBenchCompletedAtomic.store(true, std::memory_order_relaxed);
}

void FrameTelemetry::OnPresent(
    ID3D12Device* device,
    uint32_t      frameIdx,
    uint32_t      renderW,
    uint32_t      renderH,
    uint32_t      outW,
    uint32_t      outH,
    int           renderType,
    int           eyeMedium,
    uint32_t      entityMvCount,
    bool          isMenuOrPaused,
    bool          activeSpliced
) noexcept {
    if (mQpcFreq.QuadPart == 0) {
        ::QueryPerformanceFrequency(&mQpcFreq);
    }
    LARGE_INTEGER nowQpc{};
    ::QueryPerformanceCounter(&nowQpc);
    double presentMs = 0.0;
    if (mHasPrevQpc && mQpcFreq.QuadPart > 0) {
        presentMs = static_cast<double>(nowQpc.QuadPart - mPrevPresentQpc.QuadPart) * 1000.0 /
                    static_cast<double>(mQpcFreq.QuadPart);
    }
    mPrevPresentQpc = nowQpc;
    mHasPrevQpc = true;

    TelemetrySnapshot snap = SettingsStore::Instance().Telemetry();
    snap.presentMs     = presentMs;
    snap.fps           = (presentMs > 0.05) ? (1000.0 / presentMs) : 0.0;
    // P0.1: Consume and reset per-frame CPU timers on every Present so menu_exit / disarm never holds stale values
    snap.cpuPreDxrMs    = mLastCpuPreDxrMs;
    snap.cpuDxrMs       = mLastCpuDxrMs;
    snap.cpuPresentMs   = mLastCpuPresentMs;
    snap.streamerMs     = mLastStreamerMs.exchange(0.0, std::memory_order_relaxed);
    snap.cpuReflexMs    = mLastCpuReflexMs;
    mLastCpuPreDxrMs    = 0.0;
    mLastCpuDxrMs       = 0.0;
    mLastCpuPresentMs   = 0.0;
    mLastCpuReflexMs    = 0.0;
    const int64_t hTicks = mCpuHookQpcTicks.exchange(0, std::memory_order_relaxed);
    snap.cpuHooksMs     = (mQpcFreq.QuadPart > 0 && hTicks > 0) ? (static_cast<double>(hTicks) * 1000.0 / static_cast<double>(mQpcFreq.QuadPart)) : 0.0;
    snap.cpuGameLogicMs = std::max(0.0, presentMs - snap.cpuPresentMs - snap.cpuReflexMs - snap.cpuPreDxrMs - snap.cpuDxrMs - snap.streamerMs - snap.cpuHooksMs);
    snap.activeTlas    = mTlasInstances.load(std::memory_order_relaxed);
    snap.activeEmit    = mActiveEmitters.load(std::memory_order_relaxed);
    snap.actorDraws    = mActorDraws.load(std::memory_order_relaxed);
    snap.actorTris     = mActorTris.load(std::memory_order_relaxed);
    snap.renderW       = renderW;
    snap.renderH       = renderH;
    snap.outputW       = outW;
    snap.outputH       = outH;
    snap.eyeMedium     = eyeMedium;
    snap.entityMvCount = entityMvCount;

    // Query VRAM every 30 frames to avoid DXGI overhead
    if ((frameIdx % 30u) == 0u || snap.vramBudgetMb == 0u) {
        uint32_t used = 0u, budget = 0u;
        QueryLocalVramMb(device, used, budget);
        snap.vramUsageMb  = used;
        snap.vramBudgetMb = budget;
        if (budget > 0u) {
            SettingsStore::Instance().ApplyLowVramDefaultsIfFirstRun(budget);
        }
    }
    LogHardwareAndSettingsIfNeeded(device, renderW, renderH, outW, outH);

    // Readback oldest completed timestamp slot (mWriteCursor points to oldest slot)
    const uint32_t readSlot = mWriteCursor % kTimestampRingSlots;
    const bool slotHadGpu = mSlotExecuted[readSlot];
    if (!slotHadGpu) {
        snap.unpackMs = 0.0; snap.actorSkinMs = 0.0; snap.tlasMs = 0.0; snap.transUnpackMs = 0.0;
        snap.b0Ms = 0.0; snap.b1VisMs = 0.0; snap.b2TraceMs = 0.0; snap.b3ResMs = 0.0; snap.b1B3Ms = 0.0;
        snap.b4vMs = 0.0; snap.b4aMs = 0.0; snap.b4bMs = 0.0; snap.b4CompMs = 0.0; snap.rayqueryMs = 0.0;
        snap.dlssMs = 0.0; snap.c2TransMs = 0.0; snap.hdrBlitMs = 0.0; snap.glassMs = 0.0;
        snap.postMs = 0.0; snap.prehudMs = 0.0; snap.finalMs = 0.0; snap.mojangPreMs = 0.0;
        snap.mojangMidMs = 0.0; snap.mojangFwdMs = 0.0; snap.mojangPostMs = 0.0; snap.totalVptGpuMs = 0.0;
        snap.presentWaitMs = IsBypassToVibrantVisuals() ? presentMs : 0.0;
    }
    if (mTimestampReadback && mGpuTimestampFreq > 0ull && slotHadGpu) {
        const double invFreqMs = 1000.0 / static_cast<double>(mGpuTimestampFreq);
        const uint32_t qMask = mSlotQueryMask[readSlot];
        D3D12_RANGE readRange{
            static_cast<SIZE_T>(readSlot * kQueriesPerSlot) * sizeof(UINT64),
            static_cast<SIZE_T>((readSlot + 1u) * kQueriesPerSlot) * sizeof(UINT64)
        };
        void* mapped = nullptr;
        if (SUCCEEDED(mTimestampReadback->Map(0u, &readRange, &mapped)) && mapped != nullptr) {
            const auto* ts = reinterpret_cast<const UINT64*>(mapped) + (readSlot * kQueriesPerSlot);
            const auto deltaQ = [&](uint32_t qA, uint32_t qB) noexcept -> double {
                const uint32_t need = (1u << qA) | (1u << qB);
                if ((qMask & need) != need) return 0.0;
                return DeltaMs(ts[qA], ts[qB], invFreqMs);
            };

            snap.unpackMs      = deltaQ(kQ_A1Start,       kQ_A1End);
            snap.actorSkinMs   = deltaQ(kQ_A2Start,       kQ_PostActorSkin);
            snap.tlasMs        = deltaQ(kQ_PostActorSkin, kQ_PostTlas);
            const double rawTransUnp = deltaQ(kQ_PostTlas, kQ_PostTransUnp);
            const uint32_t nestedNeed = (1u << kQ_A1Start) | (1u << kQ_A1End) | (1u << kQ_PostTlas) | (1u << kQ_PostTransUnp);
            const bool unpackNested = ((qMask & nestedNeed) == nestedNeed) &&
                                      (ts[kQ_A1Start] >= ts[kQ_PostTlas]) && (ts[kQ_PostTransUnp] >= ts[kQ_A1End]);
            snap.transUnpackMs = unpackNested ? std::max(0.0, rawTransUnp - snap.unpackMs) : rawTransUnp;
            snap.b0Ms          = deltaQ(kQ_PostTransUnp,  kQ_PostB0);
            snap.b1VisMs       = deltaQ(kQ_PostB0,        kQ_PostB1);
            snap.b2TraceMs     = deltaQ(kQ_PostB1,        kQ_PostB2);
            snap.b3ResMs       = deltaQ(kQ_PostB2,        kQ_PostB3);
            snap.b1B3Ms        = snap.b1VisMs + snap.b2TraceMs + snap.b3ResMs;
            snap.b4vMs         = deltaQ(kQ_PostB3,        kQ_PostB4v);
            snap.b4aMs         = deltaQ(kQ_PostB4v,       kQ_PostB4a);
            snap.b4bMs         = deltaQ(kQ_PostB4a,       kQ_PostB4b);
            snap.b4CompMs      = snap.b4vMs + snap.b4aMs + snap.b4bMs;
            snap.rayqueryMs    = snap.b0Ms + snap.b1B3Ms + snap.b4CompMs;
            snap.dlssMs        = deltaQ(kQ_PostB4b,       kQ_PostDlss);
            snap.c2TransMs     = deltaQ(kQ_PostDlss,      kQ_PostC2);
            snap.hdrBlitMs     = mSlotHasFwdSplice[readSlot] ? deltaQ(kQ_CPreStart, kQ_CPreEnd) : 0.0;
            snap.glassMs       = deltaQ(kQ_CStart,        kQ_PostGlass);
            snap.postMs        = deltaQ(kQ_PostGlass,     kQ_PostFinalPost);
            snap.prehudMs      = deltaQ(kQ_BStart,        kQ_BEnd);
            snap.finalMs       = snap.postMs;

            snap.mojangPreMs   = deltaQ(kQ_A1End, kQ_A2Start);
            snap.mojangMidMs   = mSlotHasFwdSplice[readSlot] ? deltaQ(kQ_PostC2, kQ_CPreStart) : 0.0;
            snap.mojangFwdMs   = mSlotHasFwdSplice[readSlot] ? deltaQ(kQ_CPreEnd, kQ_CStart) : deltaQ(kQ_PostC2, kQ_CStart);
            snap.mojangPostMs  = deltaQ(kQ_PostFinalPost, kQ_BStart);

            snap.totalVptGpuMs = snap.unpackMs + snap.actorSkinMs + snap.tlasMs + snap.transUnpackMs +
                                 snap.rayqueryMs + snap.dlssMs + snap.c2TransMs + snap.hdrBlitMs +
                                 snap.glassMs + snap.postMs + snap.prehudMs;
            snap.presentWaitMs = std::max(0.0, presentMs - (snap.totalVptGpuMs + snap.mojangPreMs + snap.mojangMidMs + snap.mojangFwdMs + snap.mojangPostMs));

            D3D12_RANGE emptyRange{ 0u, 0u };
            mTimestampReadback->Unmap(0u, &emptyRange);
        }
        mSlotExecuted[readSlot] = false;
        mSlotQueryMask[readSlot] = 0u;
    }

    // Update 240-frame rolling history & compute P50/P95/P99/1%-low FPS (copy out of mutex; skip sort when idle)
    const bool needPercentiles = mBenchActive || overlay::ImGuiOverlay::Instance().IsMenuOpen();
    std::array<float, kHistorySize> sorted{};
    uint32_t histCount = 0u;
    {
        std::lock_guard<std::mutex> lock(mHistoryMutex);
        const uint32_t idx = mHistory.offset;
        mHistory.presentMs[idx]     = static_cast<float>(snap.presentMs);
        mHistory.totalVptGpuMs[idx] = static_cast<float>(snap.totalVptGpuMs);
        mHistory.rayqueryMs[idx]    = static_cast<float>(snap.rayqueryMs);
        mHistory.dlssRrMs[idx]      = static_cast<float>(snap.dlssMs);
        mHistory.mojangFwdMs[idx]   = static_cast<float>(snap.mojangFwdMs);
        mHistory.cpuStreamerMs[idx] = static_cast<float>(snap.streamerMs);
        mHistory.offset = (idx + 1u) % kHistorySize;
        if (mHistory.count < kHistorySize) {
            ++mHistory.count;
        }
        if (needPercentiles && mHistory.count >= 4u) {
            histCount = mHistory.count;
            std::copy_n(mHistory.presentMs.begin(), histCount, sorted.begin());
        }
    }
    if (histCount >= 4u) {
        std::sort(sorted.begin(), sorted.begin() + histCount);
        snap.p50Ms = sorted[(histCount * 50u) / 100u];
        snap.p95Ms = sorted[std::min(histCount - 1u, (histCount * 95u) / 100u)];
        snap.p99Ms = sorted[std::min(histCount - 1u, (histCount * 99u) / 100u)];
        snap.onePctLowFps = (snap.p99Ms > 0.05) ? (1000.0 / snap.p99Ms) : 0.0;
    }

    SettingsStore::Instance().UpdateTelemetry(snap);

    // Log hitches (> 33.3 ms) asynchronously when in-world (rate-limited to 1/250ms so 25-30 FPS never spams)
    const uint64_t nowMs = ::GetTickCount64();
    if (!isMenuOrPaused && frameIdx > 30u && presentMs > 0.1 && presentMs < 2000.0) {
        ++mPerfWin.frames;
        if (presentMs > 33.3) ++mPerfWin.hitches33;
        if (presentMs > 50.0) ++mPerfWin.hitches50;
        if (presentMs > mPerfWin.maxPresentMs) mPerfWin.maxPresentMs = presentMs;
        mPerfWin.presentMs      += snap.presentMs;
        mPerfWin.totalVptGpuMs  += snap.totalVptGpuMs;
        mPerfWin.unpackMs       += snap.unpackMs;
        mPerfWin.actorSkinMs    += snap.actorSkinMs;
        mPerfWin.tlasMs         += snap.tlasMs;
        mPerfWin.transUnpackMs  += snap.transUnpackMs;
        mPerfWin.b0Ms           += snap.b0Ms;
        mPerfWin.b1VisMs        += snap.b1VisMs;
        mPerfWin.b2TraceMs      += snap.b2TraceMs;
        mPerfWin.b3ResMs        += snap.b3ResMs;
        mPerfWin.b4vMs          += snap.b4vMs;
        mPerfWin.b4aMs          += snap.b4aMs;
        mPerfWin.b4bMs          += snap.b4bMs;
        mPerfWin.dlssMs         += snap.dlssMs;
        mPerfWin.c2TransMs      += snap.c2TransMs;
        mPerfWin.hdrBlitMs      += snap.hdrBlitMs;
        mPerfWin.glassMs        += snap.glassMs;
        mPerfWin.postMs         += snap.postMs;
        mPerfWin.prehudMs       += snap.prehudMs;
        mPerfWin.mojangPreMs    += snap.mojangPreMs;
        mPerfWin.mojangMidMs    += snap.mojangMidMs;
        mPerfWin.mojangFwdMs    += snap.mojangFwdMs;
        mPerfWin.mojangPostMs   += snap.mojangPostMs;
        mPerfWin.presentWaitMs  += snap.presentWaitMs;
        mPerfWin.cpuPreDxrMs    += snap.cpuPreDxrMs;
        mPerfWin.cpuDxrMs       += snap.cpuDxrMs;
        mPerfWin.cpuPresentMs   += snap.cpuPresentMs;
        mPerfWin.streamerMs     += snap.streamerMs;
        mPerfWin.cpuReflexMs    += snap.cpuReflexMs;
        mPerfWin.cpuHooksMs     += snap.cpuHooksMs;
        mPerfWin.cpuGameLogicMs += snap.cpuGameLogicMs;
        mPerfWin.lastVramUsed    = snap.vramUsageMb;
        mPerfWin.lastVramBudg    = snap.vramBudgetMb;
        mPerfWin.lastRw          = snap.renderW;
        mPerfWin.lastRh          = snap.renderH;
        mPerfWin.lastOw          = snap.outputW;
        mPerfWin.lastOh          = snap.outputH;
        mPerfWin.lastTlas        = snap.activeTlas;
        mPerfWin.lastEmit        = snap.activeEmit;
        mPerfWin.lastActDraws    = snap.actorDraws;
        mPerfWin.lastActTris     = snap.actorTris;

        if (mLastPerfLogMs == 0ull) {
            mLastPerfLogMs = nowMs;
        } else if ((nowMs - mLastPerfLogMs) >= 10000ull) {
            mLastPerfLogMs = nowMs;
            FlushPeriodicPerfLog("VPT_PERF");
        }
    }
    const bool isLowPowerFrame = (snap.p50Ms >= 80.0) ||
                                 (snap.presentMs >= 80.0 && snap.cpuReflexMs < 0.05 && snap.totalVptGpuMs < 8.0);
    if (!isMenuOrPaused && activeSpliced && slotHadGpu && !isLowPowerFrame && presentMs > 33.3 && frameIdx > 30u && (nowMs - mLastHitchLogMs) >= 250ull) {
        mLastHitchLogMs = nowMs;
        char buf[640]{};
        std::snprintf(
            buf, sizeof(buf),
            "[Hitch] f=%u pres=%.2fms vptGpu=%.2fms (unp=%.2f skin=%.2f tlas=%.2f b0=%.2f b1=%.2f b2=%.2f b3=%.2f b4v=%.2f b4a=%.2f b4b=%.2f dlss=%.2f c2=%.2f gls=%.2f post=%.2f) moj(pre=%.2f fwd=%.2f pst=%.2f) wait=%.2f cpu(pre=%.2f dxr=%.2f prs=%.2f str=%.2f gm=%.2f) sc(tlas=%u emit=%u)",
            frameIdx, snap.presentMs, snap.totalVptGpuMs, snap.unpackMs, snap.actorSkinMs, snap.tlasMs,
            snap.b0Ms, snap.b1VisMs, snap.b2TraceMs, snap.b3ResMs, snap.b4vMs, snap.b4aMs, snap.b4bMs,
            snap.dlssMs, snap.c2TransMs, snap.glassMs, snap.postMs,
            snap.mojangPreMs, snap.mojangFwdMs, snap.mojangPostMs, snap.presentWaitMs,
            snap.cpuPreDxrMs, snap.cpuDxrMs, snap.cpuPresentMs, snap.streamerMs, snap.cpuGameLogicMs,
            snap.activeTlas, snap.activeEmit
        );
        AsyncLogger::Instance().LogHitch(buf);
    }

    // Tick benchmark delay countdown & record benchmark row if active
    if (mBenchActive && mBenchDelaySec > 0.0) {
        const double elapsedSec = (mQpcFreq.QuadPart > 0)
            ? (static_cast<double>(nowQpc.QuadPart - mBenchDelayStartQpc.QuadPart) / static_cast<double>(mQpcFreq.QuadPart))
            : mBenchDelaySec;
        if (elapsedSec < mBenchDelaySec) {
            mBenchDelayRemainingSec.store(static_cast<float>(mBenchDelaySec - elapsedSec), std::memory_order_relaxed);
        } else {
            mBenchDelaySec = 0.0;
            mBenchDelayRemainingSec.store(0.0f, std::memory_order_relaxed);
            mBenchCapturingAtomic.store(true, std::memory_order_relaxed);
        }
    }
    if (mBenchActive && mBenchDelaySec <= 0.0 && !isMenuOrPaused) {
        BenchRow row{};
        row.frame          = frameIdx;
        row.presentMs      = snap.presentMs;
        row.totalVptGpuMs  = snap.totalVptGpuMs;
        row.unpackMs       = snap.unpackMs;
        row.actorSkinMs    = snap.actorSkinMs;
        row.tlasMs         = snap.tlasMs;
        row.transUnpackMs  = snap.transUnpackMs;
        row.b0Ms           = snap.b0Ms;
        row.b1B3Ms         = snap.b1B3Ms;
        row.b4vMs          = snap.b4vMs;
        row.b4aMs          = snap.b4aMs;
        row.b4bMs          = snap.b4bMs;
        row.rayqueryMs     = snap.rayqueryMs;
        row.dlssRrMs       = snap.dlssMs;
        row.c2TransMs      = snap.c2TransMs;
        row.hdrBlitMs      = snap.hdrBlitMs;
        row.glassMs        = snap.glassMs;
        row.postMs         = snap.postMs;
        row.prehudMs       = snap.prehudMs;
        row.mojangPreMs    = snap.mojangPreMs;
        row.mojangMidMs    = snap.mojangMidMs;
        row.mojangFwdMs    = snap.mojangFwdMs;
        row.mojangPostMs   = snap.mojangPostMs;
        row.presentWaitMs  = snap.presentWaitMs;
        row.cpuPreDxrMs    = snap.cpuPreDxrMs;
        row.cpuDxrMs       = snap.cpuDxrMs;
        row.cpuPresentMs   = snap.cpuPresentMs;
        row.cpuStreamerMs  = snap.streamerMs;
        row.cpuReflexMs    = snap.cpuReflexMs;
        row.cpuHooksMs     = snap.cpuHooksMs;
        row.cpuGameLogicMs = snap.cpuGameLogicMs;
        row.tlasInstances  = snap.activeTlas;
        row.activeEmitters = snap.activeEmit;
        row.actorDraws     = snap.actorDraws;
        row.actorTris      = snap.actorTris;
        row.vramUsedMb     = snap.vramUsageMb;
        row.vramBudgetMb   = snap.vramBudgetMb;
        row.renderW        = snap.renderW;
        row.renderH        = snap.renderH;
        row.outW           = snap.outputW;
        row.outH           = snap.outputH;
        row.renderType     = renderType;
        mBenchRows.push_back(row);
        mBenchCapturedCount.store(static_cast<uint32_t>(mBenchRows.size()), std::memory_order_relaxed);
        if (mBenchRows.size() >= mBenchTargetFrames) {
            FlushBenchmarkCsv();
        }
    }
}

FrameTelemetry::HistorySnapshot FrameTelemetry::GetHistory() const noexcept {
    std::lock_guard<std::mutex> lock(mHistoryMutex);
    return mHistory;
}

} // namespace vibrantpt::core
