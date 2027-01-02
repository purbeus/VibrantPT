#include "standalone/StandaloneChunkStreamer.h"
#include "core/SettingsStore.h"
#include "interop/BedrockHostApiV1.h"
#include "interop/BedrockHostApiV3.h"
#include "interop/InteropHost.h"
#include "dxr/CutoutAlphaAtlas.h"
#include "EmissivePalette.h"
#include "dxr/RenderDragonUnpackPass.h"
#include "dxr/AccelerationStructureManager.h"
#include "hook/SimpleGBufferFrontend.h"
#include "terrain/MaterialPropertyTable.h"

#include <MinHook.h>
#include <Windows.h>
#include <atomic>

extern "C" std::atomic<int> g_StandaloneSehProbeDepth;
extern "C" void VibrantPtBeginSehProbe() noexcept;
extern "C" void VibrantPtEndSehProbe() noexcept;
#include "core/LogDir.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace vibrantpt::standalone {

namespace {

struct SubchunkKey {
    int32_t cx = 0;
    int32_t cy = 0;
    int32_t cz = 0;
    bool operator==(const SubchunkKey& o) const noexcept { return cx == o.cx && cy == o.cy && cz == o.cz; }
};

struct SubchunkKeyHash {
    size_t operator()(const SubchunkKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) * 73856093ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cy)) * 19349663ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) * 83492791ull;
        return static_cast<size_t>(h);
    }
};

struct CachedBlockInfo {
    uint8_t voxelClass    = 0u; // 0=air, 1=opaque-cube, 2=foliage-cutout, 3=water, 4=partial-opaque (stair/slab)
    uint8_t matIdTop      = 0u;
    uint8_t matIdSide     = 0u;
    uint8_t shapeKind     = 0u; // 0=full-cube, 1=stair, 2=half-slab
    uint8_t shapeMeta     = 0u; // stair: [0..1]=wdir (0=+X,1=-X,2=+Z,3=-Z), [2]=upsideDn; slab: [0]=top
    uint8_t isEmissive    = 0u;
    uint8_t isSmallEmit   = 0u;
    uint8_t ipbrClass     = 0u;
    uint8_t transTintId   = 0u;
    uint16_t cutoutMaskId = 0u; // w66c: 1-based CutoutAlphaAtlas 16x16 WIC bitmask ID (0=procedural fallback)
    uint32_t packTopRgb24 = 0u; // Active resource-pack RGB24 from BedrockHostApiV2 (0 = fallback to matId)
    uint32_t packSideRgb24 = 0u;
    uint8_t  packTintMode = 0u; // 0=none, 1=grass, 2=foliage, 3=water, 4=spruce, 5=birch
    uint16_t topTileId    = 0u; // 1-based active-pack Texture2DArray slice ID (BedrockHostApiV3)
    uint16_t sideTileId   = 0u;
    uint16_t bottomTileId = 0u;
    uint8_t  tileFlags    = 0u; // BEDROCK_TILE_FLAG_*
    uint8_t  skipSimpleRaster = 0u; // 1 for native animated block entities (chests/shulkers/pots/beds)
    uint8_t  surfaceExtraFlags = 0u; // kTerrainQuadExtra* (from MaterialPropertyTable + exact model UV/glass flags)
    float   radiance[3]{};
    float   radius        = 14.0f;
    uint32_t blockTypeId  = 0u;
};

struct LiveBiomePalette {
    uint8_t gr = 145u, gg = 189u, gb = 89u;
    uint8_t fr = 119u, fg = 171u, fb = 47u;
    uint8_t waterTintIdx = 0u; // Matches BedrockLOD LivePatchLoop kWaterTintTable[0..11]
};

bool TryReadChunk3dBiomeQuartsSafe(
    const void*                 lcPtr,
    const BedrockStructOffsets& st,
    int32_t                     sampleY,
    LiveBiomePalette            outQuarts[16]
) noexcept;

const BedrockHostApiV2* QueryHostApiV2Streamer() noexcept {
    static std::atomic<const BedrockHostApiV2*> sCached{ nullptr };
    if (const auto* p = sCached.load(std::memory_order_acquire)) return p;
    if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
        if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV2>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV2"))) {
            if (const BedrockHostApiV2* api = fn(BEDROCK_HOST_API_ABI_V2)) {
                sCached.store(api, std::memory_order_release);
                return api;
            }
        }
    }
    return nullptr;
}

const BedrockHostApiV3* QueryHostApiV3Streamer() noexcept {
    static std::atomic<const BedrockHostApiV3*> sCached{ nullptr };
    if (const auto* p = sCached.load(std::memory_order_acquire)) return p;
    if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
        if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV3>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV3"))) {
            const BedrockHostApiV3* api = fn(BEDROCK_HOST_API_ABI_V3);
            if (api != nullptr && api->structSize >= sizeof(BedrockHostApiV3) && api->abiVersion == BEDROCK_HOST_API_ABI_V3) {
                sCached.store(api, std::memory_order_release);
                return api;
            }
        }
    }
    return nullptr;
}

inline float EncodePackRgb15UvPrefix(uint32_t rgb24, uint8_t tintMode, const LiveBiomePalette& bPal) noexcept {
    if (rgb24 == 0u) return 0.0f;
    uint32_t r = (rgb24 >> 16u) & 0xFFu;
    uint32_t g = (rgb24 >> 8u)  & 0xFFu;
    uint32_t b =  rgb24         & 0xFFu;
    // Apply biome colormap tint strictly from BlockVisualRegistry's exact tintMode (zero RGB-diff heuristics!)
    if (tintMode != 0u) {
        uint32_t tr = 255u, tg = 255u, tb = 255u;
        if (tintMode == 1u)      { tr = bPal.gr; tg = bPal.gg; tb = bPal.gb; }
        else if (tintMode == 2u) { tr = bPal.fr; tg = bPal.fg; tb = bPal.fb; }
        else if (tintMode == 4u) { tr = 97u;     tg = 153u;    tb = 97u;     } // spruce
        else if (tintMode == 5u) { tr = 128u;    tg = 167u;    tb = 85u;     } // birch
        r = (r * tr) / 255u;
        g = (g * tg) / 255u;
        b = (b * tb) / 255u;
    }
    const uint32_t r5 = std::min<uint32_t>(31u, (r + 4u) >> 3u);
    const uint32_t g5 = std::min<uint32_t>(31u, (g + 4u) >> 3u);
    const uint32_t b5 = std::min<uint32_t>(31u, (b + 4u) >> 3u);
    const uint32_t pk = (r5 << 10u) | (g5 << 5u) | b5;
    return static_cast<float>(pk + 4u);
}

inline void TagVertsPackRgb(
    std::vector<BridgeChunkVertex>& verts,
    size_t                          startIdx,
    float                           topPrefix,
    float                           sidePrefix
) noexcept {
    if (topPrefix <= 0.0f && sidePrefix <= 0.0f) return;
    const size_t n = verts.size();
    for (size_t i = startIdx; i < n; ++i) {
        auto& v = verts[i];
        const int8_t ny = static_cast<int8_t>((v.packedNormalFlags >> 8u) & 0xFFu);
        const float pref = (ny > 64) ? topPrefix : sidePrefix;
        if (pref > 0.0f) {
            v.uv[1] = pref + std::clamp(v.uv[1], 0.01f, 0.99f);
        }
    }
}

using FnRenderChunkBuilderBuild = void(__fastcall*)(
    void* self, void* renderChunkGeometry, bool a3, int a4, bool a5, const void* a6
);
using FnGetExistingChunk = void(__fastcall*)(
    void* chunkSource, std::shared_ptr<void>* outChunk, const int32_t chunkPos[2]
);
using FnGetElement = const void*(__fastcall*)(const void* storage, uint16_t index);

using FnRenderChunkBuilderBuildAo = void(__fastcall*)(
    void* self, void* renderChunkGeometry, uint8_t transparentLeaves, int32_t lightingType, uint8_t forExport, const void* lightingModelCapabilities
);
using FnTessellatorEnd = void*(__fastcall*)(
    void* self, void* outMceMesh, uint32_t storageType, const void* debugNameView, uint16_t flags
);
FnRenderChunkBuilderBuild   g_OrigRenderChunkBuilderBuild   = nullptr;
FnRenderChunkBuilderBuildAo g_OrigRenderChunkBuilderBuildAo = nullptr;
FnTessellatorEnd            g_OrigTessellatorEnd            = nullptr;
void*                       g_BuildHookTarget               = nullptr;
void*                       g_BuildAoHookTarget             = nullptr;
void*                       g_TessEndHookTarget             = nullptr;

struct ActiveBuildAoCtx {
    void*   builder = nullptr;
    void*   rcg     = nullptr;
    int32_t cx      = 0;
    int32_t cy      = 0;
    int32_t cz      = 0;
    bool    active  = false;
};
thread_local ActiveBuildAoCtx tl_BuildAoCtx{};
std::atomic<uint32_t>         g_Track1HarvestLogs{ 0u };
std::atomic<uint32_t>         g_Track1HarvestCount{ 0u };

BedrockStructOffsets      g_Structs{};
bool TryReadRcgSubchunkPosSeh(const void* renderChunkGeometry, uint32_t rcgPosOff, int32_t& outCx, int32_t& outCy, int32_t& outCz) noexcept {
    if (renderChunkGeometry == nullptr) return false;
    VibrantPtBeginSehProbe();
    bool ok = false;
    __try {
        const auto* pos = reinterpret_cast<const int32_t*>(
            static_cast<const uint8_t*>(renderChunkGeometry) + rcgPosOff
        );
        outCx = pos[0] >> 4;
        outCy = pos[1] >> 4;
        outCz = pos[2] >> 4;
        ok    = (outCy >= -8 && outCy <= 24);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    VibrantPtEndSehProbe();
    return ok;
}

void HarvestTerrainMeshFromTessellatorSafe(const ActiveBuildAoCtx& ctx, void* tessellator) noexcept;
void (*g_LogFn)(const char*) = nullptr;
std::atomic<void*>        g_LatestChunkSource{ nullptr };
std::atomic<void*>        g_FallbackChunkSource{ nullptr };
std::atomic<void*>        g_ActiveDimChunkSource{ nullptr };
std::atomic<bool>         g_WorldResetPending{ false };
std::atomic<uint32_t> g_EditDiagLogs{ 0u };
bool                      g_HasSeededOnce = false;
int32_t                   g_LastSeedCy    = 0x7FFFFFFF;
std::atomic<uint32_t>     g_BuildHits{ 0u };
std::atomic<int>          g_LastBuildErr{ 0 };

std::mutex                                          g_QueueMutex;
std::deque<SubchunkKey>                             g_DirtyQueue;
std::unordered_set<SubchunkKey, SubchunkKeyHash>    g_QueuedSet;
std::unordered_set<SubchunkKey, SubchunkKeyHash>    g_BuiltSet;
std::unordered_map<SubchunkKey, uint8_t, SubchunkKeyHash> g_EmptyBuildCounts;
std::unordered_map<SubchunkKey, uint32_t, SubchunkKeyHash> g_EmptyRetryFrame;
std::unordered_set<SubchunkKey, SubchunkKeyHash>           g_SettledEmptySet;
std::unordered_set<SubchunkKey, SubchunkKeyHash>           g_BlockEditKeys;
std::unordered_set<SubchunkKey, SubchunkKeyHash>           g_NearResetRetriedSet;
struct NearResetRetryItem {
    SubchunkKey key{};
    uint32_t    dueTick = 0u;
};
std::deque<NearResetRetryItem>                             g_NearResetRetryQueue;
uint32_t                                                   g_TicksSinceWorldReset = 0u;
uint32_t                                                   g_EmptyRetryTick = 0u;

// w54/v2-1A: Thread-safe toroidal 256^3 voxel-ID cache + SubChunk storage-pointer tracker + camera block pos
struct VoxelSlice4K { uint8_t data[4096]; };
struct VoxelSlotOwner { int32_t cx = 0x7FFFFFFF, cy = 0x7FFFFFFF, cz = 0x7FFFFFFF; };
std::mutex                                                      g_VoxelCacheMutex;
std::unordered_map<SubchunkKey, VoxelSlice4K, SubchunkKeyHash>  g_VoxelSliceCache;
VoxelSlotOwner                                                  g_VoxelSlotOwners[16][16][16]{};
std::unordered_map<SubchunkKey, const void*, SubchunkKeyHash>   g_BuiltStorPtr;
std::atomic<int32_t> g_CamSubX{ 0 }, g_CamSubY{ 4 }, g_CamSubZ{ 0 };
std::atomic<float>   g_DetectedNativeChunks{ 16.0f };
std::atomic<float>   g_BuildWindowMaxChunks{ 0.0f };
uint32_t             g_NatDistProbeTicks = 0u;
std::atomic<int32_t> g_CamBlkX{ 0 }, g_CamBlkZ{ 0 };

// v2 Phase 1A: Off-thread subchunk meshing worker (keeps Bedrock render-thread Tick() <= 0.25 ms)
struct PendingMeshJob {
    SubchunkKey           key{};
    bool                  isBlockEdit = false;
    int32_t               camCx = 0;
    int32_t               camCz = 0;
    uint64_t              worldEpoch = 0ull;
    std::shared_ptr<void> lcC;
    std::shared_ptr<void> lcPX;
    std::shared_ptr<void> lcNX;
    std::shared_ptr<void> lcPZ;
    std::shared_ptr<void> lcNZ;
};
std::mutex                 g_MeshJobMutex;
std::condition_variable    g_MeshJobCv;
std::deque<PendingMeshJob> g_MeshJobs;
std::thread                g_MeshWorker;
bool                       g_MeshWorkerRunning = false;
bool                       g_MeshWorkerStop    = false;
std::atomic<uint64_t>      g_MeshWorkerEpoch{ 1ull };
std::atomic<RuntimeBridge*> g_MeshWorkerBridge{ nullptr };
std::atomic<uint32_t>*     g_MeshWorkerStreamedCount = nullptr;
std::atomic<bool>*         g_MeshWorkerLoggedFirst   = nullptr;

void TrySubmitLocalVoxelSliceLocked(const SubchunkKey& k, const uint8_t ids4096[4096], bool forceUpload = false) noexcept {
    const int32_t ccx = g_CamSubX.load(std::memory_order_relaxed);
    const int32_t ccy = g_CamSubY.load(std::memory_order_relaxed);
    const int32_t ccz = g_CamSubZ.load(std::memory_order_relaxed);
    if (std::abs(k.cx - ccx) > 7 || std::abs(k.cy - ccy) > 7 || std::abs(k.cz - ccz) > 7) {
        return; // Strictly outside +/-7 (15x15x15 < 16^3): NEVER wrap and corrupt local toroidal slots!
    }
    auto& own = g_VoxelSlotOwners[static_cast<uint32_t>(k.cx) & 15u][static_cast<uint32_t>(k.cy) & 15u][static_cast<uint32_t>(k.cz) & 15u];
    if (!forceUpload && own.cx == k.cx && own.cy == k.cy && own.cz == k.cz) {
        return;
    }
    own.cx = k.cx; own.cy = k.cy; own.cz = k.cz;
    dxr::RenderDragonUnpackPass::SubmitVoxelBlockIdSubchunk(k.cx, k.cy, k.cz, ids4096);
}

void ResetVoxelOwnershipTableLocked() noexcept {
    for (int x = 0; x < 16; ++x)
        for (int y = 0; y < 16; ++y)
            for (int z = 0; z < 16; ++z)
                g_VoxelSlotOwners[x][y][z] = VoxelSlotOwner{};
}

void OnSubchunkEvictedFromGpu(int32_t cx, int32_t cy, int32_t cz) noexcept {
    if (hook::SimpleGBufferFrontend::Instance().IsInstalled()) {
        hook::SimpleGBufferFrontend::Instance().RemoveSubchunk(dxr::SubchunkKey{ cx, cy, cz }, 0ull);
    }
    const SubchunkKey k{ cx, cy, cz };
    std::lock_guard<std::mutex> lk(g_QueueMutex);
    g_BuiltSet.erase(k);
    g_EmptyBuildCounts.erase(k);
    g_EmptyRetryFrame.erase(k);
    g_SettledEmptySet.erase(k);
}
std::atomic<uint64_t>                                   g_BlockCacheEpoch{ 1ull };
thread_local std::unordered_map<const void*, CachedBlockInfo> g_BlockCache;
thread_local uint64_t                                   g_BlockCacheLocalEpoch = 0ull;
thread_local uint32_t                                   g_BlockCachePackEpoch  = 0u;

struct Chunk2DKey {
    int32_t cx = 0;
    int32_t cz = 0;
    bool operator==(const Chunk2DKey& o) const noexcept { return cx == o.cx && cz == o.cz; }
};
struct Chunk2DKeyHash {
    size_t operator()(const Chunk2DKey& k) const noexcept {
        return static_cast<size_t>((static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) * 73856093ull) ^
                                   (static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) * 83492791ull));
    }
};
std::mutex                                               g_LiveLodMutex;
std::deque<Chunk2DKey>                                   g_LiveLodQueue;
std::unordered_set<Chunk2DKey, Chunk2DKeyHash>           g_LiveLodQueuedSet;
std::unordered_set<Chunk2DKey, Chunk2DKeyHash>           g_LiveLodUrgentSet;
std::unordered_map<Chunk2DKey, uint32_t, Chunk2DKeyHash> g_LiveLodSubchunkMask;
std::atomic<int32_t>                                     g_LiveLodCamCx{ 0 };
std::atomic<int32_t>                                     g_LiveLodCamCz{ 0 };

void EnqueueLiveLodChunk(int32_t cx, int32_t cz, bool urgent, int32_t hintedCy = -999) noexcept {
    if (!interop::InteropHost::Instance().WantsLiveChunkSnapshots()) return;
    const Chunk2DKey k{ cx, cz };
    const uint32_t subBit = (hintedCy >= -4 && hintedCy <= 19)
        ? (1u << static_cast<uint32_t>(hintedCy + 4))
        : 0u;
    std::lock_guard<std::mutex> lk(g_LiveLodMutex);
    if (urgent) {
        g_LiveLodSubchunkMask.erase(k);
        g_LiveLodUrgentSet.insert(k);
    } else if (auto it = g_LiveLodSubchunkMask.find(k); it != g_LiveLodSubchunkMask.end()) {
        // Re-capture automatically whenever a NEW subchunk (e.g. upper airship subchunks cy=7..10 on Realms!)
        // streams in after the initial ground capture!
        if (subBit == 0u || ((it->second & subBit) != 0u)) return;
    }
    if (g_LiveLodQueuedSet.find(k) != g_LiveLodQueuedSet.end()) return;
    if (g_LiveLodQueue.size() >= 1024u) {
        // Evict the furthest non-urgent chunk from camera so fast Elytra flight NEVER drops nearby islands/builds!
        const int32_t camX = g_LiveLodCamCx.load(std::memory_order_relaxed);
        const int32_t camZ = g_LiveLodCamCz.load(std::memory_order_relaxed);
        const int32_t incDist = std::max(std::abs(cx - camX), std::abs(cz - camZ));
        size_t worstIdx = g_LiveLodQueue.size();
        int32_t worstDist = urgent ? -1 : incDist;
        for (size_t i = 0u; i < g_LiveLodQueue.size(); ++i) {
            const Chunk2DKey& qk = g_LiveLodQueue[i];
            if (g_LiveLodUrgentSet.find(qk) != g_LiveLodUrgentSet.end()) continue;
            const int32_t d = std::max(std::abs(qk.cx - camX), std::abs(qk.cz - camZ));
            if (d > worstDist) {
                worstDist = d;
                worstIdx  = i;
            }
        }
        if (worstIdx >= g_LiveLodQueue.size()) return;
        g_LiveLodQueuedSet.erase(g_LiveLodQueue[worstIdx]);
        g_LiveLodQueue[worstIdx] = g_LiveLodQueue.back();
        g_LiveLodQueue.pop_back();
    }
    g_LiveLodQueuedSet.insert(k);
    if (urgent) g_LiveLodQueue.push_front(k);
    else        g_LiveLodQueue.push_back(k);
}

void EnqueueSubchunk(int32_t cx, int32_t cy, int32_t cz, bool urgent) noexcept {
    if (cy < -8 || cy > 24) return;
    const SubchunkKey k{ cx, cy, cz };
    std::lock_guard<std::mutex> lk(g_QueueMutex);
    g_BuiltSet.erase(k);
    g_EmptyBuildCounts.erase(k);
    g_EmptyRetryFrame.erase(k);
    g_SettledEmptySet.erase(k);
    if (g_QueuedSet.find(k) != g_QueuedSet.end()) return;
    if (g_DirtyQueue.size() >= 8192u) return;
    g_QueuedSet.insert(k);
    if (urgent) {
        g_DirtyQueue.push_front(k);
    } else {
        g_DirtyQueue.push_back(k);
    }
}

void TryCaptureBuildInfo(void* self, void* renderChunkGeometry) noexcept {
    __try {
        if (self != nullptr) {
            void* cs = *reinterpret_cast<void* const*>(
                static_cast<const uint8_t*>(self) + g_Structs.rcbLocalSource
            );
            if (cs != nullptr) {
                g_LatestChunkSource.store(cs, std::memory_order_release);
            }
            g_BuildHits.fetch_add(1u, std::memory_order_relaxed);
        }
        if (renderChunkGeometry != nullptr) {
            const auto* pos = reinterpret_cast<const int32_t*>(
                static_cast<const uint8_t*>(renderChunkGeometry) + g_Structs.rcgPosition
            );
            const int32_t cx = pos[0] >> 4;
            const int32_t cy = pos[1] >> 4;
            const int32_t cz = pos[2] >> 4;
            EnqueueSubchunk(cx, cy, cz, true);
            EnqueueLiveLodChunk(cx, cz, false, cy);
            const int32_t dx = std::abs(cx - g_CamSubX.load(std::memory_order_relaxed));
            const int32_t dz = std::abs(cz - g_CamSubZ.load(std::memory_order_relaxed));
            const float obsChunks = static_cast<float>(std::max(dx, dz) + 1);
            if (obsChunks >= 6.0f && obsChunks <= 64.0f) {
                float curMax = g_BuildWindowMaxChunks.load(std::memory_order_relaxed);
                while (obsChunks > curMax && !g_BuildWindowMaxChunks.compare_exchange_weak(curMax, obsChunks, std::memory_order_relaxed)) {}
                float curDet = g_DetectedNativeChunks.load(std::memory_order_relaxed);
                if (obsChunks > curDet) {
                    const float fastUp = std::clamp(curDet * 0.70f + obsChunks * 0.30f, 6.0f, 64.0f);
                    g_DetectedNativeChunks.store(fastUp, std::memory_order_relaxed);
                    interop::InteropHost::Instance().SetDetectedNativeDistBlocks(fastUp * 16.0f);
                }
            }
            // Prefer full-world Dimension::mChunkSource over RenderChunkBuilder::mLocalSource (tiny 3x3 worker window)
            void* fullCs = g_ActiveDimChunkSource.load(std::memory_order_acquire);
            if (fullCs == nullptr) fullCs = g_FallbackChunkSource.load(std::memory_order_acquire);
            interop::InteropHost::Instance().NotifyChunkBuilt(cx, cy, cz, fullCs);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall DetourRenderChunkBuilderBuild(
    void* self, void* renderChunkGeometry, bool a3, int a4, bool a5, const void* a6
) {
    g_OrigRenderChunkBuilderBuild(self, renderChunkGeometry, a3, a4, a5, a6);
    TryCaptureBuildInfo(self, renderChunkGeometry);
}

void __fastcall DetourRenderChunkBuilderBuildAo(
    void* self, void* renderChunkGeometry, uint8_t transparentLeaves, int32_t lightingType, uint8_t forExport, const void* lightingModelCapabilities
) {
    bool stripAo = core::SettingsStore::Instance().StripVanillaVertexAO();
    if (!stripAo) {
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
        if (sHostV3 != nullptr && sHostV3->GetPassSkipFlags != nullptr) {
            stripAo = (sHostV3->GetPassSkipFlags() & HOST_DISABLE_BAKED_VERTEX_AO) != 0u;
        }
    }
    // Force Flat lighting (zero baked corner AO) whenever stripAo or Simple Mode frontend is active
    const bool simpleFeOn = core::SettingsStore::Instance().Snapshot().enableSimpleFrontend;
    const int32_t effectiveLighting = ((stripAo || simpleFeOn) && lightingType == 2) ? 1 : lightingType;
    static std::atomic<uint32_t> sAoLogCount{ 0u };
    if (sAoLogCount.fetch_add(1u, std::memory_order_relaxed) < 5u && g_LogFn != nullptr) {
        char abuf[224]{};
        std::snprintf(
            abuf, sizeof(abuf),
            "[STANDALONE_AO] build() observed lightingType=%d transparentLeaves=%u forExport=%u caps=%p -> override=%d",
            lightingType, static_cast<unsigned>(transparentLeaves), static_cast<unsigned>(forExport),
            lightingModelCapabilities, effectiveLighting
        );
        g_LogFn(abuf);
    }
    const ActiveBuildAoCtx prevCtx = tl_BuildAoCtx;
    ActiveBuildAoCtx nextCtx{};
    if (self != nullptr && renderChunkGeometry != nullptr && simpleFeOn) {
        if (TryReadRcgSubchunkPosSeh(renderChunkGeometry, g_Structs.rcgPosition, nextCtx.cx, nextCtx.cy, nextCtx.cz)) {
            nextCtx.builder = self;
            nextCtx.rcg     = renderChunkGeometry;
            nextCtx.active  = true;
        }
    }
    tl_BuildAoCtx = nextCtx;
    struct BuildAoCtxGuard {
        ActiveBuildAoCtx saved;
        ~BuildAoCtxGuard() { tl_BuildAoCtx = saved; }
    } ctxGuard{ prevCtx };
    g_OrigRenderChunkBuilderBuildAo(self, renderChunkGeometry, transparentLeaves, effectiveLighting, forExport, lightingModelCapabilities);
}

void* __fastcall DetourTessellatorEnd(
    void* self, void* outMceMesh, uint32_t storageType, const void* debugNameView, uint16_t flags
) {
    if (tl_BuildAoCtx.active && self != nullptr && tl_BuildAoCtx.builder != nullptr &&
        hook::SimpleGBufferFrontend::Instance().IsInstalled()) {
        HarvestTerrainMeshFromTessellatorSafe(tl_BuildAoCtx, self);
    }
    return g_OrigTessellatorEnd(self, outMceMesh, storageType, debugNameView, flags);
}

uint32_t PackNormal24(float nx, float ny, float nz, uint8_t flags) noexcept {
    auto enc = [](float v) noexcept -> uint32_t {
        const int s = static_cast<int>(std::clamp(v, -1.0f, 1.0f) * 127.0f);
        return static_cast<uint32_t>(static_cast<uint8_t>(static_cast<int8_t>(s)));
    };
    return enc(nx) | (enc(ny) << 8u) | (enc(nz) << 16u) | (static_cast<uint32_t>(flags) << 24u);
}

void EmitCubeFace(
    std::vector<BridgeChunkVertex>& verts,
    std::vector<uint32_t>&          indices,
    int                             bx,
    int                             by,
    int                             bz,
    int                             faceDir,
    uint8_t                         flags,
    bool                            padTangent = false
) {
    static constexpr float kFaceNorms[6][3] = {
        {  0.0f,  1.0f,  0.0f }, // +Y
        {  0.0f, -1.0f,  0.0f }, // -Y
        {  1.0f,  0.0f,  0.0f }, // +X
        { -1.0f,  0.0f,  0.0f }, // -X
        {  0.0f,  0.0f,  1.0f }, // +Z
        {  0.0f,  0.0f, -1.0f }, // -Z
    };
    static constexpr float kFaceCorners[6][4][3] = {
        { {0,1,0}, {0,1,1}, {1,1,1}, {1,1,0} }, // +Y
        { {0,0,0}, {1,0,0}, {1,0,1}, {0,0,1} }, // -Y
        { {1,0,0}, {1,1,0}, {1,1,1}, {1,0,1} }, // +X
        { {0,0,1}, {0,1,1}, {0,1,0}, {0,0,0} }, // -X
        { {1,0,1}, {1,1,1}, {0,1,1}, {0,0,1} }, // +Z
        { {0,0,0}, {0,1,0}, {1,1,0}, {1,0,0} }, // -Z
    };
    static constexpr float kQuadUv[4][2] = { {0,0}, {0,1}, {1,1}, {1,0} };
    constexpr float kEdgePad = 0.002f;

    const uint32_t base = static_cast<uint32_t>(verts.size());
    const uint32_t pnf  = PackNormal24(
        kFaceNorms[faceDir][0], kFaceNorms[faceDir][1], kFaceNorms[faceDir][2], flags
    );

    for (int c = 0; c < 4; ++c) {
        BridgeChunkVertex v{};
        for (int a = 0; a < 3; ++a) {
            float coord = kFaceCorners[faceDir][c][a];
            if (padTangent && kFaceNorms[faceDir][a] == 0.0f) {
                coord = (coord < 0.5f) ? -kEdgePad : (1.0f + kEdgePad);
            }
            v.position[a] = static_cast<float>(a == 0 ? bx : (a == 1 ? by : bz)) + coord;
        }
        v.uv[0]             = kQuadUv[c][0];
        v.uv[1]             = kQuadUv[c][1];
        v.packedNormalFlags = pnf;
        verts.push_back(v);
    }

    indices.push_back(base + 0u);
    indices.push_back(base + 1u);
    indices.push_back(base + 2u);
    indices.push_back(base + 0u);
    indices.push_back(base + 2u);
    indices.push_back(base + 3u);
}

void EmitSubBox(
    std::vector<BridgeChunkVertex>& verts,
    std::vector<uint32_t>&          indices,
    int                             bx,
    int                             by,
    int                             bz,
    float                           x0,
    float                           y0,
    float                           z0,
    float                           x1,
    float                           y1,
    float                           z1,
    uint8_t                         matTop,
    uint8_t                         matSide,
    uint8_t                         cullMask
) {
    if (x1 <= x0 + 1e-4f || y1 <= y0 + 1e-4f || z1 <= z0 + 1e-4f) return;
    static constexpr float kFaceNorms[6][3] = {
        {  0.0f,  1.0f,  0.0f }, {  0.0f, -1.0f,  0.0f },
        {  1.0f,  0.0f,  0.0f }, { -1.0f,  0.0f,  0.0f },
        {  0.0f,  0.0f,  1.0f }, {  0.0f,  0.0f, -1.0f },
    };
    const float fx = static_cast<float>(bx);
    const float fy = static_cast<float>(by);
    const float fz = static_cast<float>(bz);
    const float c[6][4][3] = {
        { {x0,y1,z0}, {x0,y1,z1}, {x1,y1,z1}, {x1,y1,z0} }, // +Y
        { {x0,y0,z0}, {x1,y0,z0}, {x1,y0,z1}, {x0,y0,z1} }, // -Y
        { {x1,y0,z0}, {x1,y1,z0}, {x1,y1,z1}, {x1,y0,z1} }, // +X
        { {x0,y0,z1}, {x0,y1,z1}, {x0,y1,z0}, {x0,y0,z0} }, // -X
        { {x1,y0,z1}, {x1,y1,z1}, {x0,y1,z1}, {x0,y0,z1} }, // +Z
        { {x0,y0,z0}, {x0,y1,z0}, {x1,y1,z0}, {x1,y0,z0} }, // -Z
    };
    const bool onBoundary[6] = {
        (y1 >= 0.999f), (y0 <= 0.001f), (x1 >= 0.999f), (x0 <= 0.001f), (z1 >= 0.999f), (z0 <= 0.001f)
    };
    static constexpr float kQuadUv[4][2] = { {0,0}, {0,1}, {1,1}, {1,0} };
    for (int d = 0; d < 6; ++d) {
        if (onBoundary[d] && ((cullMask & (1u << d)) != 0u)) continue;
        const uint32_t base = static_cast<uint32_t>(verts.size());
        const uint8_t matId = static_cast<uint8_t>(((d == 0) ? matTop : matSide) & 0x3Fu);
        const uint32_t pnf  = PackNormal24(kFaceNorms[d][0], kFaceNorms[d][1], kFaceNorms[d][2], matId);
        for (int k = 0; k < 4; ++k) {
            BridgeChunkVertex v{};
            v.position[0] = fx + c[d][k][0];
            v.position[1] = fy + c[d][k][1];
            v.position[2] = fz + c[d][k][2];
            v.uv[0] = kQuadUv[k][0];
            v.uv[1] = kQuadUv[k][1];
            v.packedNormalFlags = pnf;
            verts.push_back(v);
        }
        indices.push_back(base + 0u); indices.push_back(base + 1u); indices.push_back(base + 2u);
        indices.push_back(base + 0u); indices.push_back(base + 2u); indices.push_back(base + 3u);
    }
}


void EmitCubeFaceUv(std::vector<BridgeChunkVertex>& v, std::vector<uint32_t>& idx, int bx, int by, int bz, int d, uint8_t f, float u) {
    const size_t s = v.size(); EmitCubeFace(v, idx, bx, by, bz, d, f); for (size_t i = s; i < v.size(); ++i) v[i].uv[0] = u;
}
void EmitSubBoxUv(std::vector<BridgeChunkVertex>& v, std::vector<uint32_t>& idx, int bx, int by, int bz, float x0, float y0, float z0, float x1, float y1, float z1, uint8_t mt, uint8_t ms, uint8_t cm, float u) {
    const size_t s = v.size(); EmitSubBox(v, idx, bx, by, bz, x0, y0, z0, x1, y1, z1, mt, ms, cm); for (size_t i = s; i < v.size(); ++i) v[i].uv[0] = u;
}

void GetTrapdoorBounds(uint8_t meta, float& x0, float& y0, float& z0, float& x1, float& y1, float& z1) noexcept {
    const bool open       = (meta & 8u) != 0u;
    const bool upsideDown = (meta & 4u) != 0u;
    const uint8_t dir     = meta & 3u;
    if (!open) {
        x0 = 0.0f; x1 = 1.0f; z0 = 0.0f; z1 = 1.0f;
        y0 = upsideDown ? 0.8125f : 0.0f;
        y1 = upsideDown ? 1.0f    : 0.1875f;
    } else if (dir == 0u) {
        x0 = 0.0f; x1 = 0.1875f; y0 = 0.0f; y1 = 1.0f; z0 = 0.0f; z1 = 1.0f;
    } else if (dir == 1u) {
        x0 = 0.8125f; x1 = 1.0f; y0 = 0.0f; y1 = 1.0f; z0 = 0.0f; z1 = 1.0f;
    } else if (dir == 2u) {
        x0 = 0.0f; x1 = 1.0f; y0 = 0.0f; y1 = 1.0f; z0 = 0.0f; z1 = 0.1875f;
    } else {
        x0 = 0.0f; x1 = 1.0f; y0 = 0.0f; y1 = 1.0f; z0 = 0.8125f; z1 = 1.0f;
    }
}

void EmitOrientedTrapdoorCutout(
    std::vector<BridgeChunkVertex>& v,
    std::vector<uint32_t>&          idx,
    int bx, int by, int bz,
    uint8_t meta, uint8_t mt, uint8_t ms, float uBase
) {
    float x0, y0, z0, x1, y1, z1;
    GetTrapdoorBounds(meta, x0, y0, z0, x1, y1, z1);
    const size_t s = v.size();
    EmitSubBox(v, idx, bx, by, bz, x0, y0, z0, x1, y1, z1, mt, ms, 0u);
    const bool open   = (meta & 8u) != 0u;
    const uint8_t dir = meta & 3u;
    const size_t broadStart = !open ? 0u : ((dir <= 1u) ? 8u : 16u);
    const size_t broadEnd   = broadStart + 8u;
    for (size_t i = 0u; i < 24u && (s + i) < v.size(); ++i) {
        auto& vert = v[s + i];
        if (i >= broadStart && i < broadEnd) {
            const float lx = vert.position[0] - static_cast<float>(bx);
            const float ly = vert.position[1] - static_cast<float>(by);
            const float lz = vert.position[2] - static_cast<float>(bz);
            if (!open) {
                vert.uv[0] = uBase + std::clamp(lx, 0.004f, 0.996f);
                vert.uv[1] = std::clamp(lz, 0.004f, 0.996f);
            } else if (dir <= 1u) {
                vert.uv[0] = uBase + std::clamp(lz, 0.004f, 0.996f);
                vert.uv[1] = std::clamp(ly, 0.004f, 0.996f);
            } else {
                vert.uv[0] = uBase + std::clamp(lx, 0.004f, 0.996f);
                vert.uv[1] = std::clamp(ly, 0.004f, 0.996f);
            }
        } else {
            vert.uv[0] = 0.0f;
            vert.uv[1] = 0.0f;
        }
    }
}

void EmitCrossQuadFlora(
    std::vector<BridgeChunkVertex>& v,
    std::vector<uint32_t>&          idx,
    int                             bx,
    int                             by,
    int                             bz,
    float                           height,
    uint8_t                         matId,
    float                           uBase
) noexcept {
    constexpr float kLo = 0.15f;
    constexpr float kHi = 0.85f;
    const float fx = static_cast<float>(bx);
    const float fy = static_cast<float>(by);
    const float fz = static_cast<float>(bz);
    const uint8_t m = static_cast<uint8_t>(matId & 0x3Fu);

    auto emitQuad = [&](float x0, float z0, float x1, float z1, float nx, float nz) {
        const uint32_t base = static_cast<uint32_t>(v.size());
        const uint32_t pnf  = PackNormal24(nx, 0.0f, nz, m);
        const float pos[4][3] = {
            { fx + x0, fy,          fz + z0 },
            { fx + x1, fy,          fz + z1 },
            { fx + x1, fy + height, fz + z1 },
            { fx + x0, fy + height, fz + z0 },
        };
        const float uvs[4][2] = {
            { uBase + 0.004f, 0.0f },
            { uBase + 0.996f, 0.0f },
            { uBase + 0.996f, 1.0f },
            { uBase + 0.004f, 1.0f },
        };
        for (int k = 0; k < 4; ++k) {
            BridgeChunkVertex vert{};
            vert.position[0]       = pos[k][0];
            vert.position[1]       = pos[k][1];
            vert.position[2]       = pos[k][2];
            vert.uv[0]             = uvs[k][0];
            vert.uv[1]             = uvs[k][1];
            vert.packedNormalFlags = pnf;
            v.push_back(vert);
        }
        // Double-sided indices so TraceShadowVisibility (back-face culling enabled) never skips reverse-lit grass/flowers.
        // Backface uses (0,3,2) + (0,2,1) so GpuDrivenTerrain's quad packer (i0,i1,i2,i5 = 0,3,2,1) gets all 4 distinct corners!
        idx.push_back(base + 0u); idx.push_back(base + 1u); idx.push_back(base + 2u);
        idx.push_back(base + 0u); idx.push_back(base + 2u); idx.push_back(base + 3u);
        idx.push_back(base + 0u); idx.push_back(base + 3u); idx.push_back(base + 2u);
        idx.push_back(base + 0u); idx.push_back(base + 2u); idx.push_back(base + 1u);
    };

    emitQuad(kLo, kLo, kHi, kHi, 0.70710678f, -0.70710678f);
    emitQuad(kLo, kHi, kHi, kLo, 0.70710678f,  0.70710678f);
}
bool ReadStdStringRawNoSeh(const uint8_t* base, char* outBuf, size_t outCap, size_t& outLen) noexcept {
    outLen = 0u;
    if (base == nullptr || outBuf == nullptr || outCap == 0u) return false;
    const size_t size = *reinterpret_cast<const size_t*>(base + 16u);
    const size_t res  = *reinterpret_cast<const size_t*>(base + 24u);
    if (size == 0u || size >= outCap || res < size) return false;
    const char* chars = (res >= 16u) ? *reinterpret_cast<const char* const*>(base) : reinterpret_cast<const char*>(base);
    if (!vibrantpt::core::IsLikelyUserPtr(chars, 0u)) return false;
    std::memcpy(outBuf, chars, size);
    outBuf[size] = '\0';
    outLen = size;
    return true;
}

const uint8_t* FindCompoundMapValueNoSeh(const uint8_t* compoundTag, const char* keyName) noexcept {
    if (compoundTag == nullptr || keyName == nullptr) return nullptr;
    // CompoundTag: +0 vptr (8B), +8 std::map._Myhead (8B), +16 std::map._Mysize (8B)
    if (!vibrantpt::core::IsLikelyUserPtr(compoundTag, 7u)) return nullptr;
    const auto* head   = *reinterpret_cast<const uint8_t* const*>(compoundTag + 8u);
    const size_t mSize = *reinterpret_cast<const size_t*>(compoundTag + 16u);
    if (!vibrantpt::core::IsLikelyUserPtr(head, 7u) || mSize == 0u || mSize > 64u) return nullptr;
    if (*(head + 25u) != 1u) return nullptr; // MSVC _Tree_node::_Isnil must be 1 on sentinel head
    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(head + 8u); // _Parent == root
    char kbuf[128]{};
    for (int step = 0; step < 64 && vibrantpt::core::IsLikelyUserPtr(node, 7u) && node != head; ++step) {
        if (*(node + 25u) != 0u) break;
        size_t klen = 0u;
        if (!ReadStdStringRawNoSeh(node + 32u, kbuf, sizeof(kbuf), klen)) return nullptr;
        const int cmp = std::strcmp(keyName, kbuf);
        if (cmp == 0) return node + 64u; // CompoundTagVariant starts at _Myval.second (+64)
        node = *reinterpret_cast<const uint8_t* const*>(node + ((cmp < 0) ? 0u : 16u));
    }
    return nullptr;
}

struct DecodedBlockStates {
    int     weirdoDir      = 0;
    int     direction      = 0;
    bool    hasDirection   = false;
    uint8_t cardinalDir    = 0u; // 0=north, 1=south, 2=west, 3=east
    bool    hasCardinalDir = false;
    bool    openBit        = false;
    bool    doorHingeBit   = false;
    bool    upperBlock     = false;
    uint8_t snowHeight      = 0u;
    uint8_t growth          = 7u;
    uint8_t doublePlantKind = 0u; // 0=grass, 1=fern, 2=sunflower, 3=syringa(lilac), 4=rose, 5=paeonia(peony)
    bool    upsideDown      = false;
    bool    topSlab        = false;
    bool    wallPost       = true;
    bool    validStates    = false;
    bool    extinguished   = false;
    bool    litBit         = false;
    bool    hasLitBit      = false;
    bool    deadBit        = false;
    uint8_t respawnCharge  = 0u;
    uint8_t torchFacing    = 0u;
    bool    hanging        = false;
    uint8_t liquidDepth    = 0u; // 0=source, 1..7=flowing slope, 8..15=falling
    uint8_t pillarAxis     = 0u; // 0=y, 1=x, 2=z
    uint8_t facingDir      = 1u; // 0=down, 1=up, 2=north(-Z), 3=south(+Z), 4=west(-X), 5=east(+X)
    bool    hasFacingDir   = false;
    uint8_t candles        = 0u; // 0..3 -> 1..4 candles / pickles
    uint8_t candleCount    = 0u; // 0..3 -> 1..4 candles (explicit NBT "candles" state)
    bool    itemFrameMapBit = false;
    bool    itemFramePhotoBit = false;
    uint8_t multiFaceBits  = 0u; // multi_face_direction_bits (bit0=down,1=up,2=north,3=south,4=west,5=east)
    uint8_t portalAxis     = 0u; // 0=x, 1=z
};

void DumpCompoundMapStatesNoSeh(const uint8_t* compoundTag, const char* blockName, const DecodedBlockStates& ds) noexcept {
    if (compoundTag == nullptr || g_LogFn == nullptr) return;
    if (!vibrantpt::core::IsLikelyUserPtr(compoundTag, 7u)) return;
    const auto* head   = *reinterpret_cast<const uint8_t* const*>(compoundTag + 8u);
    const size_t mSize = *reinterpret_cast<const size_t*>(compoundTag + 16u);
    if (!vibrantpt::core::IsLikelyUserPtr(head, 7u) || mSize == 0u || mSize > 64u || *(head + 25u) != 1u) return;

    char msg[512]{};
    int pos = std::snprintf(msg, sizeof(msg), "[STANDALONE_NBT_STATE] name=%s dir=%d(%d) card=%u(%d) open=%d hinge=%d upper=%d raw=[",
        blockName ? blockName : "?", ds.direction, ds.hasDirection ? 1 : 0,
        static_cast<unsigned>(ds.cardinalDir), ds.hasCardinalDir ? 1 : 0,
        ds.openBit ? 1 : 0, ds.doorHingeBit ? 1 : 0, ds.upperBlock ? 1 : 0);

    const uint8_t* stack[32]{};
    int sp = 0;
    const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 8u);
    int visited = 0;
    while ((vibrantpt::core::IsLikelyUserPtr(cur, 7u) && cur != head && *(cur + 25u) == 0u) || sp > 0) {
        while (vibrantpt::core::IsLikelyUserPtr(cur, 7u) && cur != head && *(cur + 25u) == 0u && sp < 32) {
            stack[sp++] = cur;
            cur = *reinterpret_cast<const uint8_t* const*>(cur + 0u);
        }
        if (sp <= 0) break;
        const uint8_t* node = stack[--sp];
        if (++visited > 24 || pos >= static_cast<int>(sizeof(msg)) - 64) break;
        char kbuf[64]{};
        size_t klen = 0u;
        if (ReadStdStringRawNoSeh(node + 32u, kbuf, sizeof(kbuf), klen)) {
            const uint8_t* v = node + 64u;
            char sbuf[40]{};
            size_t slen = 0u;
            if (ReadStdStringRawNoSeh(v + 8u, sbuf, sizeof(sbuf), slen)) {
                pos += std::snprintf(msg + pos, sizeof(msg) - pos, "%s=\"%s\" ", kbuf, sbuf);
            } else {
                const int32_t iv = *reinterpret_cast<const int32_t*>(v + 8u);
                const uint8_t bv = *reinterpret_cast<const uint8_t*>(v + 8u);
                pos += std::snprintf(msg + pos, sizeof(msg) - pos, "%s=i:%d/b:%u ", kbuf, iv, static_cast<unsigned>(bv));
            }
        }
        cur = *reinterpret_cast<const uint8_t* const*>(node + 16u);
    }
    if (pos > 0 && pos < static_cast<int>(sizeof(msg)) - 2) {
        msg[pos++] = ']';
        msg[pos] = '\0';
    }
    g_LogFn(msg);
}

std::atomic<int32_t>  g_DiscoveredSerIdOff{ -1 };
std::atomic<uint32_t> g_SerIdProbeTries{ 0u };
std::atomic<bool>     g_SerIdDiagLogged{ false };

void TryDumpCompoundMapStatesSafe(const void* blkPtr, const char* blockName, const DecodedBlockStates& ds) noexcept {
    if (blkPtr == nullptr || g_LogFn == nullptr) return;
    const int32_t serOff = g_DiscoveredSerIdOff.load(std::memory_order_acquire);
    if (serOff < 0) return;
    __try {
        const uint8_t* sv = FindCompoundMapValueNoSeh(static_cast<const uint8_t*>(blkPtr) + serOff, "states");
        DumpCompoundMapStatesNoSeh(sv, blockName, ds);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ProbeCompoundTagAtNoSeh(const uint8_t* base, size_t mapOff, const uint8_t*& outStatesVar) noexcept {
    outStatesVar = nullptr;
    const uint8_t* ct = base + mapOff - 8u;
    const uint8_t* sv = FindCompoundMapValueNoSeh(ct, "states");
    if (sv == nullptr) return false;
    if (FindCompoundMapValueNoSeh(ct, "name") == nullptr) return false;
    outStatesVar = sv;
    return true;
}

int32_t DiscoverSerIdOffsetSafe(const void* blkPtr, int32_t& outFirstHitOff, uint32_t& outBestMapCount) noexcept {
    outFirstHitOff  = -1;
    outBestMapCount = 0u;
    if (blkPtr == nullptr) return -1;
    ::VibrantPtBeginSehProbe();
    const auto* blk = static_cast<const uint8_t*>(blkPtr);
    for (uint32_t off = 120u; off <= 448u; off += 8u) {
        __try {
            const uint8_t* sv = nullptr;
            if (ProbeCompoundTagAtNoSeh(blk + off, 8u, sv)) {
                ::VibrantPtEndSehProbe();
                return static_cast<int32_t>(off);
            }
            // Track any plausible MSVC std::map header for diagnostics if exact match fails
            const auto* head = *reinterpret_cast<const uint8_t* const*>(blk + off);
            const size_t sz  = *reinterpret_cast<const size_t*>(blk + off + 8u);
            if (head != nullptr && sz >= 2u && sz <= 16u && *(head + 25u) == 1u) {
                if (outFirstHitOff < 0) {
                    outFirstHitOff  = static_cast<int32_t>(off);
                    outBestMapCount = static_cast<uint32_t>(sz);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    ::VibrantPtEndSehProbe();
    return -1;
}

bool TryReadBlockStatesSafe(const void* blkPtr, DecodedBlockStates& out) noexcept {
    out = {};
    if (blkPtr == nullptr) return false;
    int32_t serOff = g_DiscoveredSerIdOff.load(std::memory_order_acquire);
    if (serOff < 0) {
        if (g_SerIdProbeTries.fetch_add(1u, std::memory_order_relaxed) < 32u) {
            int32_t candMap = -1;
            uint32_t candSz = 0u;
            const int32_t found = DiscoverSerIdOffsetSafe(blkPtr, candMap, candSz);
            if (found >= 0) {
                g_DiscoveredSerIdOff.store(found, std::memory_order_release);
                serOff = found;
                if (g_LogFn != nullptr) {
                    char dbuf[192]{};
                    std::snprintf(dbuf, sizeof(dbuf), "[STANDALONE_BLOCK_PROBE] Auto-discovered Block::mSerializationId at +%d", found);
                    g_LogFn(dbuf);
                }
            } else if (!g_SerIdDiagLogged.exchange(true, std::memory_order_acq_rel) && g_LogFn != nullptr) {
                char dbuf[192]{};
                std::snprintf(dbuf, sizeof(dbuf), "[STANDALONE_BLOCK_PROBE] mSerializationId not found in +120..+448 (candMapOff=%d candSz=%u)", candMap, candSz);
                g_LogFn(dbuf);
            }
        }
    }
    if (serOff < 0) return false;
    __try {
        const auto* serCt = static_cast<const uint8_t*>(blkPtr) + static_cast<size_t>(serOff);
        const uint8_t* statesVar = FindCompoundMapValueNoSeh(serCt, "states");
        if (statesVar == nullptr) return false;
        if (const uint8_t* wd = FindCompoundMapValueNoSeh(statesVar, "weirdo_direction"); wd != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(wd + 8u);
            if (v >= 0 && v <= 3) { out.weirdoDir = v; out.validStates = true; }
        }
        if (const uint8_t* dr = FindCompoundMapValueNoSeh(statesVar, "direction"); dr != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(dr + 8u);
            if (v >= 0 && v <= 3) { out.direction = v; out.hasDirection = true; out.validStates = true; }
        }
        if (const uint8_t* ob = FindCompoundMapValueNoSeh(statesVar, "open_bit"); ob != nullptr) {
            out.openBit     = (*reinterpret_cast<const uint8_t*>(ob + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* dh = FindCompoundMapValueNoSeh(statesVar, "door_hinge_bit"); dh != nullptr) {
            out.doorHingeBit = (*reinterpret_cast<const uint8_t*>(dh + 8u)) != 0u;
            out.validStates  = true;
        }
        if (const uint8_t* ub = FindCompoundMapValueNoSeh(statesVar, "upper_block_bit"); ub != nullptr) {
            out.upperBlock  = (*reinterpret_cast<const uint8_t*>(ub + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* sh = FindCompoundMapValueNoSeh(statesVar, "height"); sh != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(sh + 8u);
            if (v >= 0 && v <= 7) { out.snowHeight = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* gr = FindCompoundMapValueNoSeh(statesVar, "growth"); gr != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(gr + 8u);
            if (v >= 0 && v <= 7) { out.growth = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* dp = FindCompoundMapValueNoSeh(statesVar, "double_plant_type"); dp != nullptr) {
            char dbuf[32]{};
            size_t dlen = 0u;
            if (ReadStdStringRawNoSeh(dp + 8u, dbuf, sizeof(dbuf), dlen)) {
                if (std::strcmp(dbuf, "fern") == 0)           out.doublePlantKind = 1u;
                else if (std::strcmp(dbuf, "sunflower") == 0) out.doublePlantKind = 2u;
                else if (std::strcmp(dbuf, "syringa") == 0)   out.doublePlantKind = 3u;
                else if (std::strcmp(dbuf, "rose") == 0)      out.doublePlantKind = 4u;
                else if (std::strcmp(dbuf, "paeonia") == 0)   out.doublePlantKind = 5u;
                else                                          out.doublePlantKind = 0u;
                out.validStates = true;
            }
        }
        if (const uint8_t* cd = FindCompoundMapValueNoSeh(statesVar, "minecraft:cardinal_direction"); cd != nullptr) {
            char cbuf[32]{};
            size_t clen = 0u;
            if (ReadStdStringRawNoSeh(cd + 8u, cbuf, sizeof(cbuf), clen)) {
                if (std::strcmp(cbuf, "south") == 0)      out.cardinalDir = 1u;
                else if (std::strcmp(cbuf, "west") == 0)  out.cardinalDir = 2u;
                else if (std::strcmp(cbuf, "east") == 0)  out.cardinalDir = 3u;
                else                                      out.cardinalDir = 0u;
                out.hasCardinalDir = true;
                out.validStates = true;
            }
        }
        if (const uint8_t* ud = FindCompoundMapValueNoSeh(statesVar, "upside_down_bit"); ud != nullptr) {
            out.upsideDown  = (*reinterpret_cast<const uint8_t*>(ud + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* vh = FindCompoundMapValueNoSeh(statesVar, "minecraft:vertical_half"); vh != nullptr) {
            char vbuf[32]{};
            size_t vlen = 0u;
            if (ReadStdStringRawNoSeh(vh + 8u, vbuf, sizeof(vbuf), vlen)) {
                out.topSlab     = (std::strcmp(vbuf, "top") == 0);
                out.validStates = true;
            }
        } else if (const uint8_t* ts = FindCompoundMapValueNoSeh(statesVar, "top_slot_bit"); ts != nullptr) {
            out.topSlab     = (*reinterpret_cast<const uint8_t*>(ts + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* wp = FindCompoundMapValueNoSeh(statesVar, "wall_post_bit"); wp != nullptr) {
            out.wallPost    = (*reinterpret_cast<const uint8_t*>(wp + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* exTag = FindCompoundMapValueNoSeh(statesVar, "extinguished"); exTag != nullptr) {
            out.extinguished = (*reinterpret_cast<const uint8_t*>(exTag + 8u)) != 0u;
            out.validStates  = true;
        }
        if (const uint8_t* tf = FindCompoundMapValueNoSeh(statesVar, "torch_facing_direction"); tf != nullptr) {
            char tbuf[32]{};
            size_t tlen = 0u;
            if (ReadStdStringRawNoSeh(tf + 8u, tbuf, sizeof(tbuf), tlen)) {
                // w51: Bedrock torch_facing_direction = supporting wall side (east=+X, west=-X, south=+Z, north=-Z)
                if (std::strcmp(tbuf, "east") == 0)       out.torchFacing = 1u;
                else if (std::strcmp(tbuf, "west") == 0)  out.torchFacing = 2u;
                else if (std::strcmp(tbuf, "south") == 0) out.torchFacing = 3u;
                else if (std::strcmp(tbuf, "north") == 0) out.torchFacing = 4u;
                else                                              out.torchFacing = 0u;
                out.validStates = true;
            }
        }
        if (const uint8_t* hg = FindCompoundMapValueNoSeh(statesVar, "hanging"); hg != nullptr) {
            out.hanging     = (*reinterpret_cast<const uint8_t*>(hg + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* litV = FindCompoundMapValueNoSeh(statesVar, "lit"); litV != nullptr) {
            out.litBit      = (*reinterpret_cast<const uint8_t*>(litV + 8u)) != 0u;
            out.hasLitBit   = true;
            out.validStates = true;
        }
        if (const uint8_t* deadV = FindCompoundMapValueNoSeh(statesVar, "dead_bit"); deadV != nullptr) {
            out.deadBit     = (*reinterpret_cast<const uint8_t*>(deadV + 8u)) != 0u;
            out.validStates = true;
        }
        if (const uint8_t* rcV = FindCompoundMapValueNoSeh(statesVar, "respawn_anchor_charge"); rcV != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(rcV + 8u);
            if (v >= 0 && v <= 4) { out.respawnCharge = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* ld = FindCompoundMapValueNoSeh(statesVar, "liquid_depth"); ld != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(ld + 8u);
            if (v >= 0 && v <= 15) { out.liquidDepth = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* pa = FindCompoundMapValueNoSeh(statesVar, "pillar_axis"); pa != nullptr) {
            char abuf[16]{};
            size_t alen = 0u;
            if (ReadStdStringRawNoSeh(pa + 8u, abuf, sizeof(abuf), alen)) {
                if (abuf[0] == 'x' || abuf[0] == 'X')      out.pillarAxis = 1u;
                else if (abuf[0] == 'z' || abuf[0] == 'Z') out.pillarAxis = 2u;
                else                                        out.pillarAxis = 0u;
                out.validStates = true;
            }
        }
        if (const uint8_t* fd = FindCompoundMapValueNoSeh(statesVar, "facing_direction"); fd != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(fd + 8u);
            if (v >= 0 && v <= 5) { out.facingDir = static_cast<uint8_t>(v); out.hasFacingDir = true; out.validStates = true; }
        } else if (const uint8_t* bf = FindCompoundMapValueNoSeh(statesVar, "minecraft:block_face"); bf != nullptr) {
            char fbuf[16]{};
            size_t flen = 0u;
            if (ReadStdStringRawNoSeh(bf + 8u, fbuf, sizeof(fbuf), flen)) {
                if (std::strcmp(fbuf, "down") == 0)       out.facingDir = 0u;
                else if (std::strcmp(fbuf, "up") == 0)    out.facingDir = 1u;
                else if (std::strcmp(fbuf, "north") == 0) out.facingDir = 2u;
                else if (std::strcmp(fbuf, "south") == 0) out.facingDir = 3u;
                else if (std::strcmp(fbuf, "west") == 0)  out.facingDir = 4u;
                else if (std::strcmp(fbuf, "east") == 0)  out.facingDir = 5u;
                out.hasFacingDir = true; out.validStates = true;
            }
        }
        if (const uint8_t* cn = FindCompoundMapValueNoSeh(statesVar, "candles"); cn != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(cn + 8u);
            if (v >= 0 && v <= 3) {
                out.candles     = static_cast<uint8_t>(v);
                out.candleCount = static_cast<uint8_t>(v);
                out.validStates = true;
            }
        } else if (const uint8_t* cc = FindCompoundMapValueNoSeh(statesVar, "cluster_count"); cc != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(cc + 8u);
            if (v >= 0 && v <= 3) { out.candles = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* ifm = FindCompoundMapValueNoSeh(statesVar, "item_frame_map_bit"); ifm != nullptr) {
            out.itemFrameMapBit = (*reinterpret_cast<const uint8_t*>(ifm + 8u)) != 0u;
            out.validStates     = true;
        }
        if (const uint8_t* ifp = FindCompoundMapValueNoSeh(statesVar, "item_frame_photo_bit"); ifp != nullptr) {
            out.itemFramePhotoBit = (*reinterpret_cast<const uint8_t*>(ifp + 8u)) != 0u;
            out.validStates       = true;
        }
        if (const uint8_t* mfd = FindCompoundMapValueNoSeh(statesVar, "multi_face_direction_bits"); mfd != nullptr) {
            const int32_t v = *reinterpret_cast<const int32_t*>(mfd + 8u);
            if (v >= 0 && v <= 63) { out.multiFaceBits = static_cast<uint8_t>(v); out.validStates = true; }
        }
        if (const uint8_t* px = FindCompoundMapValueNoSeh(statesVar, "portal_axis"); px != nullptr) {
            char pbuf[16]{};
            size_t plen = 0u;
            if (ReadStdStringRawNoSeh(px + 8u, pbuf, sizeof(pbuf), plen)) {
                out.portalAxis  = (pbuf[0] == 'z' || pbuf[0] == 'Z') ? 1u : 0u;
                out.validStates = true;
            }
        }
        return out.validStates;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadStdStringToBuf(const void* stdStrPtr, char* outBuf, size_t outCap, size_t& outLen) noexcept {
    outLen = 0u;
    if (stdStrPtr == nullptr || outBuf == nullptr || outCap == 0u) return false;
    __try {
        // MSVC x64 std::string (32 bytes): _Bx (16 bytes), _Mysize (+16, 8 bytes), _Myres (+24, 8 bytes).
        const auto* base  = static_cast<const uint8_t*>(stdStrPtr);
        const size_t size = *reinterpret_cast<const size_t*>(base + 16u);
        const size_t res  = *reinterpret_cast<const size_t*>(base + 24u);
        if (size == 0u || size >= outCap || res < size) return false;
        const char* chars = (res >= 16u)
            ? *reinterpret_cast<const char* const*>(base)
            : reinterpret_cast<const char*>(base);
        if (chars == nullptr) return false;
        std::memcpy(outBuf, chars, size);
        outBuf[size] = '\0';
        outLen = size;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outLen = 0u;
        return false;
    }
}

bool TryReadBlockRawFields(
    const void*               blkPtr,
    const BedrockStructOffsets& st,
    bool&                     outIsFull,
    bool&                     outIsOpaqueFull,
    uint8_t&                  outLightEmission,
    char*                     nameBuf,
    size_t                    nameCap,
    size_t&                   nameLen
) noexcept {
    outIsFull        = false;
    outIsOpaqueFull  = false;
    outLightEmission = 0u;
    nameLen          = 0u;
    if (blkPtr == nullptr) return false;
    __try {
        const auto* blk = static_cast<const uint8_t*>(blkPtr);
        const auto* bt  = *reinterpret_cast<const uint8_t* const*>(blk + st.blkBlockType);
        // w39b: CachedComponentData is 8B at +112; BlockComponentDirectData (mDirectData) begins at +120.
        const auto* dd  = blk + st.blkCachedCompData + 8u;
        outIsFull        = (*reinterpret_cast<const uint8_t*>(dd + st.bcddIsFullBlock)) != 0u;
        outIsOpaqueFull  = (*reinterpret_cast<const uint8_t*>(dd + st.bcddIsOpaqueFullBlock)) != 0u;
        outLightEmission = (*reinterpret_cast<const uint8_t*>(dd + st.bcddLightEmission)) & 0x0Fu;
        if (bt != nullptr) {
            TryReadStdStringToBuf(bt + st.btNameInfo + st.btFullNameStrOffset, nameBuf, nameCap, nameLen);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

CachedBlockInfo ClassifyBlockRaw(const void* blkPtr, const BedrockStructOffsets& st) noexcept {
    if (blkPtr == nullptr) return {};
    const BedrockHostApiV2* hostV2 = QueryHostApiV2Streamer();
    const uint32_t curPackEp = (hostV2 != nullptr && hostV2->GetBlockVisualEpoch != nullptr) ? hostV2->GetBlockVisualEpoch() : 0u;
    const uint64_t curBcEp = g_BlockCacheEpoch.load(std::memory_order_acquire);
    if (g_BlockCacheLocalEpoch != curBcEp || g_BlockCachePackEpoch != curPackEp) {
        g_BlockCache.clear();
        g_BlockCacheLocalEpoch = curBcEp;
        g_BlockCachePackEpoch  = curPackEp;
    }
    if (auto it = g_BlockCache.find(blkPtr); it != g_BlockCache.end()) {
        return it->second;
    }

    CachedBlockInfo info{};
    char nameBuf[256]{};
    size_t nameLen = 0u;
    bool isFull = false;
    bool isOpaqueFull = false;
    uint8_t lightEmission = 0u;

    if (!TryReadBlockRawFields(blkPtr, st, isFull, isOpaqueFull, lightEmission, nameBuf, sizeof(nameBuf), nameLen)) {
        return {};
    }
    const std::string_view typeName(nameBuf, nameLen);

    auto has = [&](std::string_view needle) noexcept {
        return typeName.find(needle) != std::string::npos;
    };

    if (typeName == "minecraft:air" || typeName == "minecraft:cave_air" ||
        typeName == "minecraft:void_air" || typeName == "minecraft:structure_void" ||
        typeName == "minecraft:client_request_placeholder_block" ||
        typeName == "minecraft:unknown" || typeName == "minecraft:reserved6" ||
        typeName == "minecraft:info_update" || typeName == "minecraft:info_update2" ||
        typeName == "minecraft:invisible_bedrock" || typeName == "minecraft:border_block" ||
        typeName == "minecraft:moving_block" || typeName == "minecraft:movingblock" ||
        has("placeholder") ||
        (typeName.empty() && !isFull && !isOpaqueFull && lightEmission == 0u)) {
        info.voxelClass = 0u;
        g_BlockCache.emplace(blkPtr, info);
        return info;
    }

    auto resolveDyeMat = [has]() noexcept -> uint8_t {
        if (has("light_gray") || has("silver")) return 27u;
        if (has("light_blue")) return 37u;
        if (has("white"))   return 26u;
        if (has("gray"))    return 28u;
        if (has("black"))   return 29u;
        if (has("brown"))   return 30u;
        if (has("red"))     return 31u;
        if (has("orange"))  return 32u;
        if (has("yellow"))  return 33u;
        if (has("lime"))    return 34u;
        if (has("green"))   return 35u;
        if (has("cyan"))    return 36u;
        if (has("blue"))    return 38u;
        if (has("purple"))  return 39u;
        if (has("magenta")) return 40u;
        if (has("pink"))    return 41u;
        return 0u;
    };
    auto resolveMat64 = [has, resolveDyeMat](int faceDir) noexcept -> uint8_t {
        if (has("sea_lantern") || has("end_rod") || has("beacon")) return 15u;
        if (has("soul_sand") || has("soul_soil")) return 4u;
        if (has("soul_")) return 18u;
        if (has("lava") || has("magma") || has("brewing") || has("shroomlight")) return 17u;
        if (has("end_portal_frame")) return 12u;
        if (has("portal") || has("crying_obsidian") || has("respawn_anchor")) return 19u;
        if (has("unlit_redstone_torch")) return 10u;
        if (has("lit_redstone_lamp")) return 16u;
        if (has("redstone_lamp")) return 10u;
        if (has("redstone_block") || has("redstone_torch")) return 20u;
        if (has("verdant_froglight")) return 34u;
        if (has("pearlescent_froglight")) return 41u;
        if (has("glowstone") || has("lantern") || has("froglight") || has("lit_pumpkin") || has("jack_o_lantern")) return 16u;
        if (has("pale_moss")) return 27u;
        if (has("moss_carpet") || has("moss_block")) return 3u;
        if (has("grass_block")) return (faceDir == 0) ? 3u : 4u;
        if (has("weeping_vines")) return 51u;
        if (has("twisting_vines")) return 52u;
        if (has("bamboo")) {
            const bool isBambooWood = has("planks") || has("mosaic") || has("slab") || has("stairs") ||
                                      has("fence") || has("door") || has("trapdoor") || has("shelf") ||
                                      has("sign") || has("button") || has("pressure_plate") || has("stripped");
            if (isBambooWood) return 60u;
            if (has("bamboo_block")) return (faceDir <= 1) ? 60u : 1u;
            return 1u;
        }
        if (has("leaves") || has("azalea") || has("vine")) {
            if (has("cherry")) return 44u;
            if (has("pale_oak")) return 45u;
            if (has("mangrove")) return 46u;
            if (has("spruce") || has("dark_oak")) return 42u;
            if (has("birch")) return 43u;
            return 1u;
        }
        if (has("wool") || has("carpet") || has("concrete") || has("terracotta") || has("stained_glass") || has("bed") || has("shulker_box") || has("banner") || has("candle")) {
            if (const uint8_t d = resolveDyeMat(); d != 0u) return d;
            if (has("shulker_box")) return 39u;
            if (has("terracotta")) return 13u;
            if (has("wool") || has("carpet")) return 26u;
        }
        if (has("_ore")) {
            if (has("deepslate")) return 6u;
            if (has("nether")) return 59u;
            return 8u;
        }
        if (has("oxidized_")) return 55u;
        if (has("weathered_")) return 21u;
        if (has("exposed_")) return 54u;
        if (has("copper") || has("lightning_rod")) return 11u;
        if (has("dark_prismarine") || has("sculk")) return 63u;
        if (has("gold") || has("honey")) return 24u;
        if (has("diamond") || has("prismarine")) return 56u;
        if (has("emerald") || has("slime")) return 57u;
        if (has("lapis")) return 23u;
        if (has("grate")) return 28u;
        if (has("iron_block") || has("iron_door") || has("iron_bars") || has("iron_trapdoor")) return 25u;
        if (has("quartz") || has("calcite") || has("snow") || has("diorite") || has("ice")) return 5u;
        if (has("red_sand")) return 58u;
        if (has("sand") || has("end_stone")) return 12u;
        if (has("netherrack") || has("nether_brick") || has("red_nether")) return 59u;
        if (has("purpur") || has("amethyst")) return 14u;
        if (has("deepslate") || has("blackstone") || has("obsidian") || has("basalt")) return 6u;
        if (has("resin") || has("pumpkin")) return 32u;
        if (has("melon")) return 34u;
        if (has("cactus")) return 35u;
        if (has("hay_block") || has("sponge")) return 60u;
        if (has("packed_mud") || has("mud_brick")) return 62u;
        if (has("mossy_")) return has("brick") ? 7u : 8u;
        if (has("moss")) return 3u;
        if (has("dirt") || has("mud") || has("podzol") || has("mycelium") || has("farmland")) return 4u;
        if (has("ender_chest")) return 6u;
        if (has("decorated_pot") || has("flower_pot")) return 13u;
        if (has("stone_brick") || has("tuff_brick")) return 7u;
        if (has("granite") || has("brick")) return 13u;
        if (has("stone") || has("cobble") || has("andesite") || has("tuff") || has("gravel") || has("clay") || has("bedrock")) return 8u;
        if (has("planks") || has("chest") || has("barrel") || has("bookshelf") || has("log") || has("wood") || has("stem") || has("hyphae") || has("stairs") || has("slab") || has("fence") || has("door") || has("trapdoor") || has("shelf") || has("mosaic")) {
            if (has("pale_oak")) return 53u;
            if (has("birch")) return 61u;
            if (has("spruce") || has("dark_oak")) return 47u;
            if (has("jungle") || has("acacia")) return 48u;
            if (has("mangrove")) return 49u;
            if (has("cherry")) return 50u;
            if (has("crimson")) return 51u;
            if (has("warped")) return 52u;
            if (has("log") || has("stem")) return 10u;
            return 9u;
        }
        if (const uint8_t d = resolveDyeMat(); d != 0u) return d;
        return 8u;
    };

    const bool isWaterBlk = (typeName == "minecraft:water" || typeName == "minecraft:flowing_water" || typeName == "minecraft:bubble_column");
    const bool isSolidEmitter =
        has("sea_lantern") || has("glowstone") || has("shroomlight") || has("froglight") ||
        has("lit_redstone_lamp") || has("redstone_lamp") || has("copper_bulb") ||
        has("jack_o_lantern") || has("lit_pumpkin") || has("beacon") || has("lava") ||
        has("magma") || has("crying_obsidian") || has("respawn_anchor") || has("creaking_heart") ||
        has("redstone_block");
    const bool isSolidGround = has("grass_block") ||
                               has("podzol") || has("mycelium") || has("moss_block") ||
                               has("mud") || has("packed_ice") || has("blue_ice");
    // w39: Non-occluding flora, decals, glass, and thin/grated panels (trapdoors/grates/bars/fences/doors/hanging lanterns)
    // stay off full-cube BLAS & cutoutVerts so skylight sea lanterns are never sealed off or tinted foliage-green.
    const bool isNonOccludingOrThin =
        has("short_grass") || has("tall_grass") || has("tallgrass") || has("fern") ||
        has("flower") || has("dandelion") || has("poppy") || has("orchid") || has("allium") ||
        has("bluet") || has("tulip") || has("daisy") || has("cornflower") || has("wither_rose") ||
        has("pink_petals") || has("wildflowers") || has("leaf_litter") || has("bush") ||
        has("mushroom") || has("fungus") || has("roots") || has("sprouts") || has("seagrass") ||
        has("kelp") || has("coral_fan") || has("rail") || has("torch") || has("candle") ||
        has("sea_pickle") || has("with_berries") || has("glow_berries") ||
        has("snow_layer") || has("pressure_plate") || has("button") ||
        has("lever") || has("redstone_wire") || has("repeater") || has("comparator") ||
        has("tripwire") || has("sign") || has("banner") || has("waterlily") ||
        has("lily_pad") ||
        has("chain") || has("ladder") || has("invisible_bedrock") ||
        has("web") || has("crop") || has("wheat") || has("cane") ||
        has("reeds") || has("sapling") ||
        has("amethyst_bud") || has("amethyst_cluster") || has("lantern");
    const bool isTrueFoliageCutout =
        has("leaves") || (has("vine") && !has("cave_vines")) || has("azalea") || has("cactus") || has("mangrove_roots");
    const bool isBambooStalk =
        has("bamboo") && !has("shelf") && !has("planks") && !has("block") && !has("mosaic") && !has("slab") &&
        !has("stairs") && !has("fence") && !has("door") && !has("trapdoor") && !has("sign") &&
        !has("button") && !has("pressure_plate") && !has("sapling");
    const bool isTrapdoorBlk  = has("trapdoor");
    const bool isShelfBlk     = has("_shelf") && !has("bookshelf");
    const bool isDoorBlk      = (has("_door") || std::strcmp(nameBuf, "minecraft:wooden_door") == 0) && !has("trapdoor");
    const bool isFenceGateBlk = has("fence_gate");
    const bool isScaffoldBlk  = has("scaffolding");
    const bool isChestPropBlk = has("chest");
    const bool isDecoratedPotBlk = has("decorated_pot");
    const bool isBedPropBlk   = (typeName == "minecraft:bed") || (has("_bed") && !has("bedrock"));
    const bool isCampfireBlk  = has("campfire");
    const bool isLowPropBlk   = has("enchanting_table") || has("daylight_detector") || has("stonecutter") ||
                                has("sculk_sensor") || has("sculk_shrieker") || has("end_portal_frame") ||
                                has("cake") || has("snow_layer") || has("dirt_path") || has("grass_path") || has("farmland") ||
                                has("carpet");
    const bool isMidPropBlk   = has("hopper") || has("cauldron") || has("composter") || has("anvil") ||
                                has("grindstone") || has("lectern") || has("bell") ||
                                has("heavy_core") || has("flower_pot") || has("skull") || (has("_head") && !has("cave_vines")) ||
                                has("conduit") || has("copper_golem_statue") ||
                                has("chorus_plant") || has("chorus_flower") || has("sniffer_egg") ||
                                has("turtle_egg") || has("dragon_egg");
    const bool isBrewingStandBlk = has("brewing_stand");
    const bool isGlowLichenBlk   = has("glow_lichen");
    const bool isNetherPortalBlk = (typeName == "minecraft:portal");
    const bool isCaveVinesBlk    = has("cave_vines");
    const bool isStairBlk       = has("stairs");
    const bool isHalfSlabBlk    = has("slab") && !has("double_");
    const bool isWallBlk        = has("wall") && !has("sign") && !has("torch") && !has("banner") && !has("fan") && !has("coral");
    const bool isFenceBlk       = has("fence") && !has("fence_gate");
    const bool isBarsBlk        = has("_bars");
    const bool isChainBlk       = has("chain");
    const bool isLightningRodBlk = has("lightning_rod");
    const bool isEndRodBlk      = has("end_rod");
    const bool isLeverBlk       = (typeName == "minecraft:lever") || has(":lever");
    const bool isCandleBlk      = has("candle") && !has("cake");
    const bool isSeaPickleBlk   = has("sea_pickle");
    const bool isLadderBlk      = (typeName == "minecraft:ladder") || has("_ladder");
    const bool isItemFrameBlk   = (typeName == "minecraft:frame") || (typeName == "minecraft:glow_frame") || has("item_frame");
    const bool isSpikeCutoutBlk = has("amethyst_cluster") || has("amethyst_bud") || has("pointed_dripstone");
    const bool isGrateBlk       = has("grate");

    const bool isTorchShadowBlk   = has("torch") && !has("torchflower");
    const bool isLanternShadowBlk = has("lantern") && !has("sea_lantern") && !has("jack_o_lantern");
    const bool isGlassPaneBlk = has("glass_pane");
    const bool isGlassCubeBlk = (has("glass") && !has("glass_pane")) || (has("ice") && !has("packed_ice") && !has("blue_ice") && !has("frosted_ice")) || has("slime") || has("honey_block");
    auto resolveGlassTint = [has]() noexcept -> uint8_t {
        if (has("slime")) return 18u; if (has("honey_block")) return 19u; if (has("tinted_glass")) return 16u; if (has("ice")) return 4u;
        if (!has("stained_glass")) return 17u;
        if (has("light_gray") || has("silver")) return 9u; if (has("light_blue")) return 4u;
        if (has("white")) return 1u; if (has("orange")) return 2u; if (has("magenta")) return 3u;
        if (has("yellow")) return 5u; if (has("lime")) return 6u; if (has("pink")) return 7u;
        if (has("gray")) return 8u; if (has("cyan")) return 10u; if (has("purple")) return 11u;
        if (has("blue")) return 12u; if (has("brown")) return 13u; if (has("green")) return 14u;
        if (has("red")) return 15u; if (has("black")) return 16u; return 17u;
    };
    std::string tileLookupKey;
    bool forceNoBiomeTint = false;
    bool forceGrassTint   = false;
    if (isWaterBlk) {
        DecodedBlockStates wds{};
        TryReadBlockStatesSafe(blkPtr, wds);
        info.voxelClass = 3u; info.matIdTop = 2u; info.matIdSide = 2u; info.transTintId = 0u;
        info.shapeMeta  = wds.liquidDepth & 15u;
    } else if (isGlassPaneBlk) {
        info.voxelClass = 5u; info.matIdTop = resolveMat64(0); info.matIdSide = resolveMat64(2); info.transTintId = resolveGlassTint();
    } else if (isGlassCubeBlk) {
        info.voxelClass = 3u; info.matIdTop = resolveMat64(0); info.matIdSide = resolveMat64(2); info.transTintId = resolveGlassTint();
    } else if (isTorchShadowBlk) {
        DecodedBlockStates tds{}; TryReadBlockStatesSafe(blkPtr, tds);
        // w82: Restore torch stick shadow proxy in BLAS (shapeKind=8 handles wall clearance so walls never self-shadow).
        info.voxelClass = 4u; info.shapeKind = 8u; info.shapeMeta = tds.torchFacing; info.matIdTop = 3u; info.matIdSide = 3u;
        if (has("unlit_redstone_torch"))      tileLookupKey = "redstone_torch_off";
        else if (has("redstone_torch"))       tileLookupKey = "redstone_torch_on";
        static std::atomic<uint32_t> sTorchLogs{ 0u };
        if (sTorchLogs.fetch_add(1u, std::memory_order_relaxed) < 4u && g_LogFn != nullptr) {
            char tbuf[192]{};
            std::snprintf(tbuf, sizeof(tbuf), "[STANDALONE_TORCH] name=%s facing=%u valid=%d", nameBuf, static_cast<unsigned>(tds.torchFacing), tds.validStates ? 1 : 0);
            g_LogFn(tbuf);
        }
    } else if (isLightningRodBlk || isEndRodBlk) {
        DecodedBlockStates rds{}; TryReadBlockStatesSafe(blkPtr, rds);
        info.voxelClass = 4u;
        info.shapeKind  = isEndRodBlk ? 24u : 23u;
        info.shapeMeta  = rds.hasFacingDir ? (rds.facingDir & 7u) : 1u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
    } else if (isLeverBlk || isCandleBlk || isSeaPickleBlk || isLadderBlk || isItemFrameBlk) {
        DecodedBlockStates pds{}; TryReadBlockStatesSafe(blkPtr, pds);
        info.voxelClass = 4u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
        if (isLeverBlk) {
            info.shapeKind = 25u; info.shapeMeta = 0u;
        } else if (isCandleBlk) {
            info.shapeKind = 26u;
            info.shapeMeta = static_cast<uint8_t>((pds.candles & 3u) | ((pds.litBit || lightEmission > 0u) ? 4u : 0u));
        } else if (isSeaPickleBlk) {
            info.shapeKind = 27u;
            info.shapeMeta = pds.candles & 3u;
        } else if (isItemFrameBlk) {
            if (pds.itemFrameMapBit) {
                // Skip emitting 12x12 wooden frame when holding a 16x16 map so Mojang's map renders cleanly!
                info.voxelClass = 0u;
                info.shapeKind  = 0u;
            } else {
                info.shapeKind = 29u;
                info.shapeMeta = static_cast<uint8_t>((pds.hasFacingDir ? (pds.facingDir & 7u) : 2u) | (has("glow") ? 8u : 0u));
                info.matIdTop  = 9u;
                info.matIdSide = 9u;
                tileLookupKey  = has("glow") ? "glow_item_frame" : "itemframe_background";
            }
        } else {
            info.shapeKind = 28u;
            info.shapeMeta = pds.hasFacingDir ? (pds.facingDir & 7u) : 2u;
        }
    } else if (isBrewingStandBlk) {
        info.voxelClass   = 7u;
        info.shapeKind    = 30u;
        info.shapeMeta    = 0u;
        info.matIdTop     = 17u;
        info.matIdSide    = 8u;
        tileLookupKey     = "brewing_stand";
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId("brewing_stand"));
    } else if (isGlowLichenBlk) {
        DecodedBlockStates glds{}; TryReadBlockStatesSafe(blkPtr, glds);
        info.voxelClass   = 7u;
        info.shapeKind    = 31u;
        info.shapeMeta    = glds.multiFaceBits & 0x3Fu;
        info.matIdTop     = 15u;
        info.matIdSide    = 15u;
        forceNoBiomeTint  = true;
        tileLookupKey     = "glow_lichen";
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId("glow_lichen"));
    } else if (isNetherPortalBlk) {
        DecodedBlockStates npds{}; TryReadBlockStatesSafe(blkPtr, npds);
        info.voxelClass   = 4u;
        info.shapeKind    = 32u;
        info.shapeMeta    = npds.portalAxis & 1u;
        info.matIdTop     = 19u;
        info.matIdSide    = 19u;
        tileLookupKey     = "portal";
    } else if (isCaveVinesBlk) {
        info.voxelClass  = 6u;
        info.shapeKind   = 2u;
        info.shapeMeta   = 1u;
        forceNoBiomeTint = true;
        if (has("head") && has("berries"))      tileLookupKey = "cave_vines_head_berries";
        else if (has("body") && has("berries")) tileLookupKey = "cave_vines_body_berries";
        else if (has("head"))                   tileLookupKey = "cave_vines_head";
        else                                    tileLookupKey = "cave_vines_body";
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId(tileLookupKey));
        info.matIdTop     = 1u;
        info.matIdSide    = 1u;
    } else if (isSpikeCutoutBlk) {
        DecodedBlockStates sds{};
        if (has("pointed_dripstone")) TryReadBlockStatesSafe(blkPtr, sds);
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        info.voxelClass = 6u;
        info.shapeKind  = 2u;
        info.shapeMeta  = 0u;
        forceNoBiomeTint = true;
        if (has("pointed_dripstone")) {
            tileLookupKey = sds.hanging ? "pointed_dripstone_down_tip" : "pointed_dripstone_up_tip";
        }
        uint32_t sMask = !tileLookupKey.empty() ? dxr::CutoutAlphaAtlas::Instance().LookupMaskId(tileLookupKey) : 0u;
        if (sMask == 0u) sMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName);
        info.cutoutMaskId = static_cast<uint16_t>(sMask);
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = info.matIdTop;
    } else if (isLanternShadowBlk) {
        DecodedBlockStates lds{}; TryReadBlockStatesSafe(blkPtr, lds);
        info.voxelClass = 4u; info.shapeKind = 9u; info.shapeMeta = lds.hanging ? 1u : 0u; info.matIdTop = 4u; info.matIdSide = 4u;
    } else if (isShelfBlk) {
        DecodedBlockStates sds{}; TryReadBlockStatesSafe(blkPtr, sds);
        info.voxelClass = 4u;
        info.shapeKind  = 12u; // Oriented 5/16-deep wall-mounted shelf
        info.shapeMeta  = sds.cardinalDir & 3u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
        static std::atomic<uint32_t> sShelfLogs{ 0u };
        if (sShelfLogs.fetch_add(1u, std::memory_order_relaxed) < 4u && g_LogFn != nullptr) {
            char sbuf[192]{};
            std::snprintf(sbuf, sizeof(sbuf), "[STANDALONE_SHELF] name=%s cardinal=%u valid=%d", nameBuf, static_cast<unsigned>(sds.cardinalDir), sds.validStates ? 1 : 0);
            g_LogFn(sbuf);
        }
    } else if (isBambooStalk) {
        info.voxelClass = 4u;
        info.shapeKind  = 10u; // Slim 3-texel centered bamboo stalk
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = info.matIdTop;
    } else if (isTrapdoorBlk) {
        DecodedBlockStates trds{}; TryReadBlockStatesSafe(blkPtr, trds);
        static std::atomic<uint32_t> sTrapNbtLogs{ 0u };
        if (sTrapNbtLogs.fetch_add(1u, std::memory_order_relaxed) < 4u) {
            TryDumpCompoundMapStatesSafe(blkPtr, nameBuf, trds);
        }
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        const uint32_t wicMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName);
        info.cutoutMaskId = static_cast<uint16_t>(wicMask);
        info.matIdTop     = resolveMat64(0);
        info.matIdSide    = resolveMat64(2);
        int effTrapDir = trds.direction & 3;
        if (!trds.hasDirection && trds.hasCardinalDir) {
            // cardinalDir {0=north(-Z), 1=south(+Z), 2=west(-X), 3=east(+X)} -> GetTrapdoorBounds dir {3, 2, 1, 0}
            static constexpr int kTrapCardToDir[4] = { 3, 2, 1, 0 };
            effTrapDir = kTrapCardToDir[trds.cardinalDir & 3u];
        }
        info.shapeMeta    = static_cast<uint8_t>((trds.openBit ? 8u : 0u) | (trds.upsideDown ? 4u : 0u) | (effTrapDir & 3));
        if (wicMask > 0u) {
            info.voxelClass = 7u; // Perforated cutout trapdoor (automatic WIC 16x16 bitmask)
            info.shapeKind  = 1u;
        } else {
            info.voxelClass = 4u;
            info.shapeKind  = 11u;
        }
    } else if (isDoorBlk) {
        DecodedBlockStates dds{}; TryReadBlockStatesSafe(blkPtr, dds);
        static std::atomic<uint32_t> sDoorNbtLogs{ 0u };
        if (sDoorNbtLogs.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            TryDumpCompoundMapStatesSafe(blkPtr, nameBuf, dds);
        }
        info.matIdTop  = resolveMat64(0);
        info.matIdSide = resolveMat64(2);
        int effDir = dds.direction & 3;
        if (!dds.hasDirection && dds.hasCardinalDir) {
            // w69: Verified 1:1 against Minecraft.Windows.exe 1.26.7003.0 DoorBlock::getVisualShapeInWorld (0x14884D370)
            // & MinecraftCardinalDirection (0x144DC186D):
            // cardinalDir {0=north, 1=south, 2=west, 3=east} -> closed cw {2(E), 0(W), 1(N), 3(S)}
            static constexpr int kCardToCw[4] = { 2, 0, 1, 3 };
            effDir = kCardToCw[dds.cardinalDir & 3u];
        }
        // Raw door bits synced with companion upper/lower half in BuildSubchunkMesh (kind=21):
        // [0..1]=dir, [2]=openBit, [3]=doorHingeBit, [4]=upperBlock
        info.shapeMeta = static_cast<uint8_t>(
            (effDir & 3) |
            (dds.openBit ? 4u : 0u) |
            (dds.doorHingeBit ? 8u : 0u) |
            (dds.upperBlock ? 16u : 0u)
        );
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        std::string halfKey(shortName);
        halfKey += dds.upperBlock ? "_top" : "_bottom";
        tileLookupKey = halfKey;
        uint32_t wicMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(halfKey);
        if (wicMask == 0u && dds.upperBlock) {
            wicMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName);
        }
        info.cutoutMaskId = static_cast<uint16_t>(wicMask);
        if (wicMask > 0u) {
            info.voxelClass = 7u;
            info.shapeKind  = 21u;
        } else {
            info.voxelClass = 4u;
            info.shapeKind  = 21u; // Solid vertical door panel (synced with upper/lower companion half)
        }
    } else if (isFenceGateBlk) {
        DecodedBlockStates fgds{}; TryReadBlockStatesSafe(blkPtr, fgds);
        int effDir = fgds.direction & 3;
        if (!fgds.hasDirection && fgds.hasCardinalDir) {
            static constexpr int kCardToCw[4] = { 2, 0, 1, 3 };
            effDir = kCardToCw[fgds.cardinalDir & 3u];
        }
        info.voxelClass = 4u;
        info.shapeKind  = 13u;
        info.shapeMeta  = static_cast<uint8_t>((fgds.openBit ? 4u : 0u) | (effDir & 3));
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
    } else if (isGrateBlk) {
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        info.voxelClass   = 7u;
        info.shapeKind    = 3u; // Full-cube copper grate (WIC 16x16 bitmask or uBase=12.0 lattice fallback)
        info.shapeMeta    = 0u;
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName));
        info.matIdTop     = resolveMat64(0);
        info.matIdSide    = resolveMat64(2);
    } else if (isScaffoldBlk) {
        info.voxelClass = 4u;
        info.shapeKind  = 14u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
    } else if (isChestPropBlk || isDecoratedPotBlk || isBedPropBlk || isCampfireBlk || isLowPropBlk || isMidPropBlk) {
        DecodedBlockStates pds{};
        if (has("snow_layer") || isCampfireBlk) TryReadBlockStatesSafe(blkPtr, pds);
        info.voxelClass = 4u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
        if (isDecoratedPotBlk)   { info.shapeKind = 22u; info.shapeMeta = 0u; }
        else if (isChestPropBlk) { info.shapeKind = 15u; info.shapeMeta = has("ender_chest") ? 1u : 0u; }
        else if (isBedPropBlk)   { info.shapeKind = 16u; info.shapeMeta = 0u; }
        else if (isCampfireBlk)  {
            const bool isSoul = has("soul_campfire");
            info.shapeKind = 17u;
            info.shapeMeta = static_cast<uint8_t>((pds.extinguished ? 1u : 0u) | (isSoul ? 2u : 0u) | ((pds.cardinalDir & 3u) << 2u));
            tileLookupKey  = pds.extinguished ? "campfire_log" : (isSoul ? "soul_campfire_log_lit" : "campfire_log_lit");
        }
        else if (has("snow_layer")) { info.shapeKind = 18u; info.shapeMeta = pds.snowHeight; }
        else if (isLowPropBlk)   {
            info.shapeKind = 19u;
            info.shapeMeta = has("carpet") ? 4u
                : ((has("dirt_path") || has("grass_path") || has("farmland")) ? 3u
                : (has("daylight_detector") ? 1u : (has("enchanting_table") || has("end_portal_frame") ? 2u : 0u)));
        }
        else                     { info.shapeKind = 20u; info.shapeMeta = has("flower_pot") ? 3u : (has("hopper") ? 1u : ((has("cauldron") || has("composter")) ? 2u : 0u)); }
    } else if (isStairBlk || isHalfSlabBlk || isWallBlk || isFenceBlk || isBarsBlk || isChainBlk) {
        DecodedBlockStates ds{};
        if (isStairBlk || isHalfSlabBlk || isWallBlk || isChainBlk) {
            TryReadBlockStatesSafe(blkPtr, ds);
        }
        info.voxelClass = ((isChainBlk && has("chain")) || isBarsBlk) ? 7u : 4u; // Crossed cutout chain & perforated bars vs partial opaque
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
        if (isStairBlk) {
            info.shapeKind = 1u;
            info.shapeMeta = static_cast<uint8_t>((ds.weirdoDir & 3) | (ds.upsideDown ? 4u : 0u));
        } else if (isHalfSlabBlk) {
            info.shapeKind = 2u;
            info.shapeMeta = ds.topSlab ? 1u : 0u;
        } else if (isWallBlk) {
            info.shapeKind = 3u;
            info.shapeMeta = ds.wallPost ? 1u : 0u;
        } else if (isFenceBlk) {
            info.shapeKind = 4u;
            info.shapeMeta = 0u;
        } else if (isBarsBlk) {
            const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
            info.shapeKind    = 5u;
            info.shapeMeta    = 0u;
            info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName));
        } else if (isChainBlk) {
            info.shapeKind = 6u; info.shapeMeta = ds.pillarAxis & 3u;
            if (has("chain")) {
                info.surfaceExtraFlags |= static_cast<uint8_t>(terrain::kTerrainQuadExtraChainUv);
            }
        } else {
            info.shapeKind = 7u; info.shapeMeta = 0u;
        }
        static std::atomic<uint32_t> s_ShapeLogs{ 0u };
        if (s_ShapeLogs.fetch_add(1u, std::memory_order_relaxed) < 8u && g_LogFn != nullptr) {
            char sbuf[256]{};
            std::snprintf(sbuf, sizeof(sbuf), "[STANDALONE_SHAPE] name=\"%s\" kind=%u meta=%u valid=%d", nameBuf, static_cast<unsigned>(info.shapeKind), static_cast<unsigned>(info.shapeMeta), ds.validStates ? 1 : 0);
            g_LogFn(sbuf);
        }
    } else if (isSolidEmitter || isSolidGround) {
        info.voxelClass = 1u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
    } else if (isTrueFoliageCutout && (has("leaves") || has("mangrove_roots"))) {
        // Keep full-cube leaves (incl. flowering_azalea_leaves) & mangrove_roots out of cross-quad flora branches!
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        info.voxelClass   = 2u;
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName));
        info.matIdTop     = resolveMat64(0);
        info.matIdSide    = info.matIdTop;
    } else if (
        !has("wildflowers") &&
        (has("flower") || has("dandelion") || has("poppy") || has("orchid") || has("allium") ||
         has("bluet") || has("tulip") || has("daisy") || has("cornflower") || has("wither_rose") ||
         has("lily_of_the_valley") || has("torchflower") || has("pitcher_plant") || has("eyeblossom") ||
         has("sunflower") || has("lilac") || has("rose_bush") || has("peony"))
    ) {
        info.voxelClass = 6u;
        info.shapeKind  = 2u; // Flowers / Stems (uBase = 4.0)
        info.shapeMeta  = (has("sunflower") || has("lilac") || has("rose_bush") || has("peony") || has("pitcher_plant")) ? 1u : 0u;
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        DecodedBlockStates fds{};
        if (info.shapeMeta != 0u) TryReadBlockStatesSafe(blkPtr, fds);
        std::string fKey(shortName);
        if (info.shapeMeta != 0u) fKey += fds.upperBlock ? "_top" : "_bottom";
        tileLookupKey = fKey;
        forceNoBiomeTint = true;
        uint32_t fMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(fKey);
        if (fMask == 0u) fMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName);
        info.cutoutMaskId = static_cast<uint16_t>(fMask);
        const uint8_t m = resolveMat64(0);
        info.matIdTop   = (m != 0u && m != 8u) ? m : 1u;
        info.matIdSide  = info.matIdTop;
    } else if (
        has("crop") || has("wheat") || has("carrots") || has("potatoes") || has("beetroot") ||
        has("sapling") || has("cane") || has("reeds") || has("sugar_cane") || has("nether_wart")
    ) {
        info.voxelClass = 6u;
        info.shapeKind  = 3u; // Crops / Saplings / Reeds
        info.shapeMeta  = 1u;
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        DecodedBlockStates cds{};
        TryReadBlockStatesSafe(blkPtr, cds);
        const std::string cropStageKey = std::string(shortName) + "_stage_" + std::to_string(cds.growth);
        tileLookupKey = cropStageKey;
        uint32_t cMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(cropStageKey);
        if (cMask == 0u) cMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName);
        info.cutoutMaskId = static_cast<uint16_t>(cMask);
        const uint8_t m = resolveMat64(0);
        info.matIdTop   = (m != 0u && m != 8u) ? m : 1u;
        info.matIdSide  = info.matIdTop;
    } else if (
        has("short_grass") || has("tall_grass") || has("tallgrass") || has("fern") ||
        has("double_plant") || has("dead_bush") || has("sweet_berry_bush") || has("firefly_bush") ||
        has("bush") || has("sprouts") || has("roots") || has("seagrass")
    ) {
        info.voxelClass = 6u;
        info.shapeKind  = 1u; // Grass / Ferns / Bushes / Legacy double_plant
        info.shapeMeta  = (has("double_plant") || has("tall_grass") || has("tallgrass") || has("large_fern") || has("sweet_berry_bush") || has("firefly_bush")) ? 1u : 0u;
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        std::string floraKey(shortName);
        DecodedBlockStates gds{};
        if (info.shapeMeta != 0u) TryReadBlockStatesSafe(blkPtr, gds);
        if (has("double_plant")) {
            static constexpr const char* kDoublePlantNames[6] = {
                "tall_grass", "large_fern", "sunflower", "lilac", "rose_bush", "peony"
            };
            static constexpr const char* kDoublePlantTexTop[6] = {
                "double_plant_grass_top", "double_plant_fern_top",
                "double_plant_sunflower_front", "double_plant_syringa_top",
                "double_plant_rose_top", "double_plant_paeonia_top"
            };
            static constexpr const char* kDoublePlantTexBot[6] = {
                "double_plant_grass_bottom", "double_plant_fern_bottom",
                "double_plant_sunflower_bottom", "double_plant_syringa_bottom",
                "double_plant_rose_bottom", "double_plant_paeonia_bottom"
            };
            const uint8_t dpKind = (gds.doublePlantKind < 6u) ? gds.doublePlantKind : 0u;
            floraKey      = kDoublePlantNames[dpKind];
            tileLookupKey = gds.upperBlock ? kDoublePlantTexTop[dpKind] : kDoublePlantTexBot[dpKind];
            if (dpKind >= 2u) {
                info.shapeKind   = 2u;
                forceNoBiomeTint = true;
            } else {
                forceGrassTint   = true;
            }
        } else if (has("tall_grass") || has("large_fern")) {
            tileLookupKey  = floraKey + (gds.upperBlock ? "_top" : "_bottom");
            forceGrassTint = true;
        } else if (has("short_grass") || has("tallgrass") || has("fern")) {
            forceGrassTint = true;
        }
        uint32_t gMask = (info.shapeMeta != 0u)
            ? dxr::CutoutAlphaAtlas::Instance().LookupMaskId(floraKey + (gds.upperBlock ? "_top" : "_bottom"))
            : 0u;
        if (gMask == 0u) gMask = dxr::CutoutAlphaAtlas::Instance().LookupMaskId(floraKey);
        info.cutoutMaskId = static_cast<uint16_t>(gMask);
        const uint8_t m = resolveMat64(0);
        info.matIdTop   = (m != 0u && m != 8u) ? m : 1u;
        info.matIdSide  = info.matIdTop;
    } else if (isNonOccludingOrThin) {
        info.voxelClass = 0u;
        info.matIdTop   = 0u;
        info.matIdSide  = 0u;
    } else if (isTrueFoliageCutout) {
        const char* shortName = (std::strncmp(nameBuf, "minecraft:", 10) == 0) ? (nameBuf + 10) : nameBuf;
        info.voxelClass   = 2u;
        info.cutoutMaskId = static_cast<uint16_t>(dxr::CutoutAlphaAtlas::Instance().LookupMaskId(shortName));
        info.matIdTop     = resolveMat64(0);
        info.matIdSide    = info.matIdTop;
    } else if (isOpaqueFull || isFull || has("double_") || has("stone") || has("dirt") || has("sand") || has("log") ||
               has("planks") || has("ore") || has("brick") || has("deepslate") || has("netherrack") ||
               has("obsidian") || has("wood") || has("terracotta") || has("concrete") || has("wool") ||
               has("ice") || has("snow") || has("clay") || has("gravel") || has("bedrock") ||
               has("copper") || has("quartz") || has("prismarine") || has("blackstone") || has("basalt") ||
               has("tuff") || has("calcite") || has("diorite") || has("granite") || has("andesite") ||
               has("purpur") || has("amethyst") || has("iron_block") || has("gold_block") || has("diamond_block") ||
               has("emerald_block") || has("lapis_block") || has("netherite") || has("end_stone") ||
               has("barrel") || has("bookshelf") || has("chest") || has("shulker_box") ||
               has("furnace") || has("smoker") ||
               has("dispenser") || has("dropper") || has("observer") || has("piston") || has("crafter")) {
        info.voxelClass = 1u;
        info.matIdTop   = resolveMat64(0);
        info.matIdSide  = resolveMat64(2);
    } else {
        info.voxelClass = 0u;
        info.matIdTop   = 0u;
        info.matIdSide  = 0u;
    }

    const bool isUnlitRedstoneTorch = has("unlit_redstone_torch") || (has("torch") && has("unlit"));
    bool isExtinguishedCampfire = false;
    if (has("campfire")) {
        DecodedBlockStates cds{};
        if (TryReadBlockStatesSafe(blkPtr, cds) && cds.extinguished) isExtinguishedCampfire = true;
    }
    bool isUnlitLantern = false;
    if (isLanternShadowBlk) {
        DecodedBlockStates lds{};
        TryReadBlockStatesSafe(blkPtr, lds);
        if (has("unlit") || lds.extinguished || (lds.hasLitBit && !lds.litBit)) {
            isUnlitLantern = true;
        }
    }
    const bool isCopperBulb = has("copper_bulb");
    bool isLitCopperBulb = false;
    if (isCopperBulb) {
        DecodedBlockStates bulbStates{};
        if (TryReadBlockStatesSafe(blkPtr, bulbStates) && bulbStates.hasLitBit) {
            isLitCopperBulb = bulbStates.litBit;
        } else {
            isLitCopperBulb = (lightEmission > 0u);
        }
    }
    bool isLitCandle = false;
    uint8_t candleCount = 0u;
    if (has("candle")) {
        DecodedBlockStates cndStates{};
        if (TryReadBlockStatesSafe(blkPtr, cndStates)) {
            candleCount = cndStates.candleCount;
            isLitCandle = cndStates.hasLitBit ? cndStates.litBit : (lightEmission > 0u);
        } else {
            isLitCandle = (lightEmission > 0u);
        }
    }
    bool isLitSeaPickle = false;
    if (has("sea_pickle")) {
        DecodedBlockStates spStates{};
        TryReadBlockStatesSafe(blkPtr, spStates);
        isLitSeaPickle = (lightEmission > 0u) && !spStates.deadBit;
    }
    bool isLitRespawnAnchor = false;
    if (has("respawn_anchor")) {
        DecodedBlockStates raStates{};
        TryReadBlockStatesSafe(blkPtr, raStates);
        isLitRespawnAnchor = (lightEmission > 0u) || (raStates.respawnCharge > 0u);
    }
    const bool isFireBlk = (typeName == "minecraft:fire") || (typeName == "minecraft:soul_fire");
    const bool isStateLitEmitter =
        isLitCandle || isLitSeaPickle || isLitRespawnAnchor ||
        ((lightEmission > 0u) && (has("creaking_heart") || has("end_portal_frame")));
    const bool isKnownEmitter =
        isFireBlk || (!isUnlitRedstoneTorch && has("torch") && !has("torchflower")) ||
        (!isUnlitLantern && isLanternShadowBlk) || has("glowstone") ||
        has("sea_lantern") || has("lava") || has("magma") || has("shroomlight") ||
        has("froglight") || (!isExtinguishedCampfire && has("campfire")) || has("soul_fire") || has("beacon") ||
        has("end_rod") || has("portal") || has("crying_obsidian") || has("lit_redstone_lamp") ||
        isStateLitEmitter || has("jack_o_lantern") || has("lit_pumpkin") || has("conduit") ||
        has("brewing_stand") || has("ender_chest") || has("dragon_egg") || has("enchanting_table") || has("amethyst_cluster") ||
        has("glow_lichen") || has("with_berries") || has("glow_berries") || has("lit_furnace") || has("lit_smoker") ||
        has("lit_blast_furnace") || (!has("closed_eyeblossom") && has("eyeblossom")) || has("firefly_bush") || isLitCopperBulb ||
        has("powered_repeater") || has("powered_comparator") || has("redstone_block") ||
        has("lit_redstone_ore") || has("lit_deepslate_redstone_ore");

    if (isKnownEmitter) {
        static std::atomic<uint32_t> s_EmitLogCount{ 0u };
        if (s_EmitLogCount.fetch_add(1u, std::memory_order_relaxed) < 5u && g_LogFn != nullptr) {
            char ebuf[320]{};
            std::snprintf(ebuf, sizeof(ebuf), "[STANDALONE_EMIT] name=\"%s\" rawEmit=%u vcls=%u", nameBuf, static_cast<unsigned>(lightEmission), static_cast<unsigned>(info.voxelClass));
            g_LogFn(ebuf);
        }
        const uint8_t effEmit = (lightEmission > 0u) ? lightEmission : 15u;
        const bool isSolidOrLiq = (info.voxelClass == 1u || info.voxelClass == 3u);
        RevoxEmitterSpec spec = LookupRevoxEmitter(typeName, effEmit, isSolidOrLiq);
        if (has("candle") && isLitCandle) {
            // Gameplay candle flame switch: 1-2 candles (0..1) = warm flame, 3-4 candles (2..3) = dyed flame
            const bool useDyedFlame = (candleCount >= 2u);
            if (!useDyedFlame) {
                spec.srgb[0] = 1.00f;
                spec.srgb[1] = 0.65f;
                spec.srgb[2] = 0.45f;
            }
            static std::atomic<uint32_t> s_CandleLogCount{ 0u };
            if (s_CandleLogCount.fetch_add(1u, std::memory_order_relaxed) < 4u && g_LogFn != nullptr) {
                char cbuf[256]{};
                std::snprintf(cbuf, sizeof(cbuf), "[STANDALONE_CANDLE] name=%s candles=%u dyed=%d",
                              nameBuf, static_cast<unsigned>(candleCount + 1u), useDyedFlame ? 1 : 0);
                g_LogFn(cbuf);
            }
        }
        info.isEmissive  = 1u;
        info.isSmallEmit = spec.smallEmitter ? 1u : 0u;
        const bool isBeaconBeamSrc = has("beacon");
        auto srgbToLin = [](float c) noexcept {
            const float cl = std::clamp(c, 0.0f, 1.0f);
            return std::pow(cl, 2.2f);
        };
        // w39: Exact StandaloneEntry.cpp Revox radiance, radius, and CONTRACT.md bit-31 solid-emitter packing.
        const float bNorm = std::clamp(spec.brightness / 22.0f, 0.15f, 1.35f);
        const float scale = 14.5f * bNorm * bNorm;
        info.radiance[0] = srgbToLin(spec.srgb[0]) * scale;
        info.radiance[1] = srgbToLin(spec.srgb[1]) * scale;
        info.radiance[2] = srgbToLin(spec.srgb[2]) * scale;
        info.radius      = 5.5f + 14.0f * std::clamp(spec.brightness / 24.0f, 0.20f, 1.25f);
        uint32_t group = 0u; // 0=Torch/Lantern/Glowstone/Lamp, 1=Sea/Frog/Beacon, 2=Soul, 3=Lava/Magma, 4=Redstone, 5=Subtle/Misc
        if (has("soul_")) {
            group = 2u;
        } else if (has("lava") || has("magma")) {
            group = 3u;
        } else if ((has("redstone") && !has("redstone_lamp")) || has("powered_repeater") || has("powered_comparator")) {
            group = 4u;
        } else if (has("sea_lantern") || has("froglight") || has("beacon") || has("conduit") || has("end_rod") || has("sea_pickle")) {
            group = 1u;
        } else if (has("portal") || has("crying_obsidian") || has("respawn_anchor")) {
            group = 1u; // w42: Bucket-0 1.0x deterministic portal light
        } else if (has("glow_lichen") || has("firefly_bush") || has("eyeblossom")) {
            group = 5u;
        }
        const bool solidClearance = (!spec.smallEmitter) && (isSolidOrLiq || has("ender_chest"));
        info.blockTypeId =
            (solidClearance ? 0x80000000u : 0u) |
            (isBeaconBeamSrc ? 0x08000000u : 0u) |
            ((group & 7u) << 24u);
    }

    auto classifyIpbr = [&]() noexcept -> uint8_t {
        if (isWaterBlk) return 2u;
        if ((has("end_portal") && !has("end_portal_frame")) || has("end_gateway")) return 56u;
        if (has("portal")) return 4u;
        if (has("tinted_glass")) return 52u;
        if (has("slime") || has("honey_block")) return 53u;
        if (has("glass") || (has("ice") && !has("packed_ice") && !has("blue_ice") && !has("frosted_ice"))) return 3u;
        if (has("packed_ice") || has("blue_ice") || has("frosted_ice")) return 31u;
        if (has("banner") || has("item_frame") || (has("sign") && info.voxelClass == 0u)) return 0u;
        if (has("shulker_box")) return 65u;
        if (has("decorated_pot")) return 66u;
        if (has("flower_pot")) return 39u;
        if (has("chorus_flower")) return 12u;
        if (has("dragon_egg")) return 59u;
        if (has("rail")) return 29u;
        if (has("frog_spawn") || ((isTrueFoliageCutout || has("leaves") || has("azalea") || has("fern") || has("sapling") || has("kelp") || has("seagrass") || has("moss_carpet")) && !has("with_berries") && !has("glow_berries") && !has("firefly_bush") && !has("eyeblossom"))) return 1u;
        if ((has("flower") || has("dandelion") || has("poppy") || has("orchid") || has("allium") || has("bluet") || has("tulip") || has("daisy") || has("cornflower") || has("wither_rose") || has("pink_petals") || has("sunflower") || has("lilac") || has("rose_bush") || has("peony")) && !has("with_berries") && !has("glow_berries")) return 64u;
        if (has("iron_ore")) return 40u; if (has("nether_gold_ore")) return 48u; if (has("gold_ore")) return 41u;
        if (has("copper_ore")) return 42u; if (has("redstone_ore")) return 43u; if (has("lapis_ore")) return 44u;
        if (has("emerald_ore")) return 45u; if (has("diamond_ore")) return 46u; if (has("quartz_ore")) return 47u;
        if (has("gilded_blackstone")) return 49u; if (has("ancient_debris")) return 50u;
        if (has("redstone_block")) return 33u; if (has("lapis_block")) return 34u; if (has("emerald_block")) return 35u;
        if (has("amethyst_cluster") || has("amethyst_bud")) return 36u; if (has("glow_lichen")) return 37u;
        if (has("enchanting_table") || has("sculk")) return 11u;
        if (has("end_portal_frame") || has("ender_chest") || has("firefly_bush") || (!has("closed_eyeblossom") && has("eyeblossom"))) return 13u;
        if (has("candle")) return isLitCandle ? 14u : 39u;
        if (has("crying_obsidian") || isLitRespawnAnchor) return 15u;
        if (has("brewing_stand")) return 26u;
        if (has("magma") || has("lava_cauldron") || has("with_berries") || has("glow_berries")) return 16u;
        if ((!isUnlitRedstoneTorch && has("redstone_torch")) || has("powered_repeater") || has("powered_comparator")) return 17u;
        if (has("end_rod")) return 63u;
        if (has("lit_furnace") || has("lit_blast_furnace") || has("lit_smoker")) return 18u;
        if (isExtinguishedCampfire) return 38u;
        if (typeName == "minecraft:soul_fire") return 58u;
        if (typeName == "minecraft:fire") return 57u;
        if (has("soul_campfire") || has("campfire") || has("jack_o_lantern") || has("lit_pumpkin")) return 62u;
        if (isUnlitLantern) return 30u;
        if (has("soul_torch") || has("soul_lantern")) return 19u;
        if (has("torch") && !isUnlitRedstoneTorch) return 20u;
        if (has("sea_lantern") || has("conduit") || isLitSeaPickle) return 24u;
        if (isCopperBulb) { if (!isLitCopperBulb) return 30u; return (has("weathered_copper_bulb") || has("oxidized_copper_bulb")) ? 54u : 55u; }
        if (has("lantern") || has("ochre_froglight") || (has("creaking_heart") && lightEmission > 0u)) return 21u;
        if (has("glowstone") || has("lit_redstone_lamp") || (has("redstone_lamp") && lightEmission > 0u) || has("shroomlight")) return 22u;
        if (has("verdant_froglight") || has("pearlescent_froglight")) return 23u;
        if (has("beacon")) return 61u;
        if (has("lava")) return 25u;
        if (has("grate") || has("mob_spawner") || has("trial_spawner") || has("vault")) return 28u;
        if (has("iron_block") || has("gold_block") || has("netherite") || has("copper") || has("lightning_rod") || has("raw_iron") || has("raw_gold") || has("anvil") || has("cauldron") || has("hopper") || has("chain") || has("_bars") || has("iron_door") || has("iron_trapdoor") || has("weighted_pressure_plate") || has("bell") || has("lodestone") || has("heavy_core") || has("smithing_table") || has("blast_furnace")) return 30u;
        if (has("diamond_block") || has("quartz") || has("prismarine") || has("amethyst_block") || has("budding_amethyst")) return 31u;
        if (has("polished_") || has("smooth_stone") || has("chiseled_") || has("deepslate_brick") || has("deepslate_tile") || has("reinforced_deepslate") || has("blackstone") || has("smooth_basalt") || has("tuff_brick") || has("obsidian") || has("purpur") || has("glazed_terracotta") || has("stone_block_slab")) return 32u;
        if (has("crimson_nylium") || has("warped_nylium") || has("warped_wart_block")) return 39u;
        if (has("planks") || has("_log") || has("_wood") || has("wooden_") || has("barrel") || has("bookshelf") || has("crafting_table") || has("lectern") || has("composter") || has("note_block") || has("jukebox") || has("chest") || has("pale_oak_") || has("oak_") || has("spruce_") || has("birch_") || has("jungle_") || has("acacia_") || has("mangrove_") || has("cherry_") || has("bamboo_") || has("crimson_") || has("warped_")) return 38u;
        if (has("grass_block")) return 60u;
        if (has("wool") || has("carpet") || has("concrete") || has("terracotta") || has("hardened_clay") || has("dirt") || has("podzol") || has("mycelium") || has("_path") || has("farmland") || has("mud") || has("moss_block") || has("sand") || has("gravel") || has("clay") || has("snow") || has("hay_block") || has("sponge") || has("netherrack") || has("end_stone")) return 39u;
        if (has("grass")) return 1u;
        return (info.voxelClass != 0u) ? 51u : 0u;
    };
    info.ipbrClass = classifyIpbr();
    // Query active resource-pack RGB24 & per-face Texture2DArray tile IDs once per unique Block*
    if (info.voxelClass != 0u && nameLen > 0u) {
        if (info.voxelClass != 3u && info.voxelClass != 5u &&
            hostV2 != nullptr && hostV2->QueryBlockVisualByName != nullptr) {
            BedrockHostBlockVisualV2 packVis{};
            if (hostV2->QueryBlockVisualByName(nameBuf, &packVis) != 0 && packVis.valid != 0u) {
                info.packTopRgb24  = packVis.topRgb24;
                info.packSideRgb24 = packVis.sideRgb24 ? packVis.sideRgb24 : packVis.topRgb24;
                info.packTintMode  = packVis.tintMode;
            }
        }
        if (const BedrockHostApiV3* hostV3 = QueryHostApiV3Streamer();
            hostV3 != nullptr && hostV3->QueryBlockTileIdsByNameV3 != nullptr) {
            BedrockHostBlockTileV3 tile{};
            bool gotTile = false;
            if (!tileLookupKey.empty()) {
                gotTile = (hostV3->QueryBlockTileIdsByNameV3(tileLookupKey.c_str(), &tile) != 0);
            }
            if (!gotTile) {
                gotTile = (hostV3->QueryBlockTileIdsByNameV3(nameBuf, &tile) != 0);
            }
            if (gotTile) {
                info.topTileId    = tile.topTileId;
                info.sideTileId   = tile.sideTileId ? tile.sideTileId : tile.topTileId;
                info.bottomTileId = tile.bottomTileId ? tile.bottomTileId : info.sideTileId;
                info.tileFlags    = tile.flags;
                if (info.packTintMode == 0u && tile.tintMode != 0u) {
                    info.packTintMode = tile.tintMode;
                }
                if ((isDoorBlk || isTrapdoorBlk) && (info.tileFlags & BEDROCK_TILE_FLAG_ALPHA_CUTOUT) != 0u) {
                    info.voxelClass = 7u;
                }
            }
        }
        if (forceNoBiomeTint) {
            info.packTintMode = 0u;
            info.tileFlags   &= static_cast<uint8_t>(~(BEDROCK_TILE_FLAG_TINT_TOP | BEDROCK_TILE_FLAG_TINT_SIDE));
        } else if (forceGrassTint) {
            if (info.packTintMode == 0u) info.packTintMode = 1u;
            info.tileFlags |= static_cast<uint8_t>(BEDROCK_TILE_FLAG_TINT_TOP | BEDROCK_TILE_FLAG_TINT_SIDE);
        }
        // Keep Mojang's native animated block entities (chests/shulkers/pots/beds) unoccluded in Simple mode
        // while still keeping their proxy geometry in DXR TLAS for accurate shadows & GI bounces!
        if (isChestPropBlk || isDecoratedPotBlk || isBedPropBlk || has("shulker_box")) {
            info.skipSimpleRaster = 1u;
        }
        // Data-driven per-block surface effects from VibrantPT/material_properties.json (zero hardcoded sparkle heuristics!)
        const auto matRule = terrain::MaterialPropertyTable::Instance().Query(typeName);
        if ((matRule.flags & terrain::kMatSurfaceSparkle) != 0u) {
            info.surfaceExtraFlags |= static_cast<uint8_t>(terrain::kTerrainQuadExtraSparkle);
        }
        if ((isGlassPaneBlk || isGlassCubeBlk) && info.transTintId == 17u) {
            info.surfaceExtraFlags |= static_cast<uint8_t>(terrain::kTerrainQuadExtraGlassClear);
        }
        if (isTorchShadowBlk) {
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(isUnlitRedstoneTorch ? terrain::kModelUvTorchUnlit : terrain::kModelUvTorchLit));
        } else if (isLightningRodBlk) {
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(terrain::kModelUvLightningRod));
        } else if (isCampfireBlk) {
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(terrain::kModelUvCampfireLog));
        } else if (has("flower_pot")) {
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(terrain::kModelUvFlowerPot));
        } else if (has("bell")) {
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(terrain::kModelUvTopLeftHalf));
        } else if (isCandleBlk) {
            const bool candleLit = ((info.shapeMeta & 4u) != 0u);
            info.surfaceExtraFlags = static_cast<uint8_t>((info.surfaceExtraFlags & 0x03u) |
                terrain::MakeModelUvExtraFlags(candleLit ? terrain::kModelUvCandleLit : terrain::kModelUvCandleUnlit));
        }
    }
    if (has("egg")) {
        static std::atomic<uint32_t> sEggDiag{ 0u };
        if (sEggDiag.fetch_add(1u, std::memory_order_relaxed) < 4u && g_LogFn != nullptr) {
            char egb[256]{};
            std::snprintf(egb, sizeof(egb), "[EGG_DIAG] name=\"%s\" ipbr=%u vcls=%u emit=%u", nameBuf, static_cast<unsigned>(info.ipbrClass), static_cast<unsigned>(info.voxelClass), static_cast<unsigned>(info.isEmissive));
            g_LogFn(egb);
        }
    }     if (g_BlockCache.size() > 8192u) {
        g_BlockCache.clear();
    }
    g_BlockCache.emplace(blkPtr, info);
    return info;
}

bool TryCallGetExistingChunkRaw(void* chunkSrc, std::shared_ptr<void>* outPtr, int32_t cx, int32_t cz, uint32_t vidx) noexcept {
    if (chunkSrc == nullptr || outPtr == nullptr) return false;
    ::VibrantPtBeginSehProbe();
    bool ok = false;
    __try {
        void* const* vtbl = *reinterpret_cast<void* const* const*>(chunkSrc);
        if (vtbl != nullptr) {
            auto fn = reinterpret_cast<FnGetExistingChunk>(vtbl[vidx]);
            if (fn != nullptr) {
                const int32_t cp[2]{ cx, cz };
                fn(chunkSrc, outPtr, cp);
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    ::VibrantPtEndSehProbe();
    return ok;
}

std::shared_ptr<void> SafeGetExistingChunk(void* chunkSrc, int32_t cx, int32_t cz, uint32_t vidx) noexcept {
    std::shared_ptr<void> out;
    if (!TryCallGetExistingChunkRaw(chunkSrc, &out, cx, cz, vidx)) {
        out.reset();
    }
    return out;
}

const void* ResolveSubChunkStorage(
    const void*               lcPtr,
    int32_t                   cy,
    const BedrockStructOffsets& st,
    int32_t&                  outMinY,
    uint32_t                  layer = 0u
) noexcept {
    if (lcPtr == nullptr || layer > 1u) return nullptr;
    __try {
        const auto* lc   = static_cast<const uint8_t*>(lcPtr);
        const int32_t minY = *reinterpret_cast<const int32_t*>(lc + st.lcMin + 4u);
        const int32_t maxY = *reinterpret_cast<const int32_t*>(lc + st.lcMax + 4u);
        if (minY < -128 || maxY > 512 || maxY <= minY) return nullptr;
        outMinY = minY;

        const int32_t worldY = cy * 16;
        if (worldY < minY || worldY >= maxY) return nullptr;
        const int32_t subIdx = (worldY - minY) >> 4;
        if (subIdx < 0) return nullptr;

        const auto* begin = *reinterpret_cast<const uint8_t* const*>(lc + st.lcSubChunks);
        const auto* end   = *reinterpret_cast<const uint8_t* const*>(lc + st.lcSubChunks + 8u);
        if (begin == nullptr || end <= begin) return nullptr;
        const size_t count = static_cast<size_t>(end - begin) / st.lcSubChunkSize;
        if (static_cast<size_t>(subIdx) >= count) return nullptr;

        const uint8_t* sc = begin + static_cast<size_t>(subIdx) * st.lcSubChunkSize;
        const void* readPtr = *reinterpret_cast<const void* const*>(sc + st.scBlocksReadPtr + static_cast<size_t>(layer) * 8u);
        if (readPtr == nullptr && st.scBlocksReadPtr >= 16u) {
            // w53: Fallback to SubChunk::mBlocks[layer] (unique_ptr at scBlocksReadPtr - 0x10) if mBlocksReadPtr not yet mirrored
            readPtr = *reinterpret_cast<const void* const*>(sc + (st.scBlocksReadPtr - 16u) + static_cast<size_t>(layer) * 8u);
        }
        return readPtr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

const void* SafeGetElement(const void* storage, uint16_t idx, uint32_t vidx) noexcept {
    if (storage == nullptr) return nullptr;
    __try {
        void* const* vtbl = *reinterpret_cast<void* const* const*>(storage);
        if (vtbl == nullptr) return nullptr;
        auto fn = reinterpret_cast<FnGetElement>(vtbl[vidx]);
        return (fn != nullptr) ? fn(storage, idx) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

struct RawMeshView {
    uint8_t         primMode   = 0u;
    const float*    positions  = nullptr; // 3 floats/vert
    size_t          vertCount  = 0u;
    const uint32_t* colors     = nullptr; // 1 uint32_t/vert (R8G8B8A8_UNORM)
    size_t          colorCount = 0u;
    const float*    uv0        = nullptr; // 2 floats/vert (raw [0..1] atlas.terrain)
    size_t          uv0Count   = 0u;
    const float*    uv1        = nullptr; // 2 floats/vert (lightmap)
    size_t          uv1Count   = 0u;
    uint32_t        layerStart[22]{};
    uint32_t        layerCount[22]{};
    bool            valid      = false;
};

bool TryExtractRawMeshViewSeh(void* builder, void* tessellator, RawMeshView& out) noexcept {
    VibrantPtBeginSehProbe();
    bool ok = false;
    __try {
        const auto* bBytes = static_cast<const uint8_t*>(builder);
        void* builderTess  = *reinterpret_cast<void* const*>(bBytes + 0x2B0u);
        if (builderTess == tessellator) {
            const auto* md = static_cast<const uint8_t*>(tessellator) + 0x08u;
            out.primMode = md[0];
            if (out.primMode == 1u || out.primMode == 2u) {
                const uint8_t* posBeg = *reinterpret_cast<const uint8_t* const*>(md + 0x08u);
                const uint8_t* posEnd = *reinterpret_cast<const uint8_t* const*>(md + 0x10u);
                if (posBeg != nullptr && posEnd > posBeg) {
                    const size_t posBytes = static_cast<size_t>(posEnd - posBeg);
                    if ((posBytes % 12u) == 0u) {
                        const size_t vCnt = posBytes / 12u;
                        if (vCnt >= 3u && vCnt <= 262144u) {
                            out.positions = reinterpret_cast<const float*>(posBeg);
                            out.vertCount = vCnt;

                            const uint8_t* colBeg = *reinterpret_cast<const uint8_t* const*>(md + 0x68u);
                            const uint8_t* colEnd = *reinterpret_cast<const uint8_t* const*>(md + 0x70u);
                            if (colBeg != nullptr && colEnd > colBeg && ((static_cast<size_t>(colEnd - colBeg) & 3u) == 0u)) {
                                out.colors     = reinterpret_cast<const uint32_t*>(colBeg);
                                out.colorCount = static_cast<size_t>(colEnd - colBeg) / 4u;
                            }

                            const uint8_t* uv0Beg = *reinterpret_cast<const uint8_t* const*>(md + 0x98u);
                            const uint8_t* uv0End = *reinterpret_cast<const uint8_t* const*>(md + 0xA0u);
                            if (uv0Beg != nullptr && uv0End > uv0Beg && ((static_cast<size_t>(uv0End - uv0Beg) & 7u) == 0u)) {
                                out.uv0      = reinterpret_cast<const float*>(uv0Beg);
                                out.uv0Count = static_cast<size_t>(uv0End - uv0Beg) / 8u;
                            }

                            const uint8_t* uv1Beg = *reinterpret_cast<const uint8_t* const*>(md + 0xB0u);
                            const uint8_t* uv1End = *reinterpret_cast<const uint8_t* const*>(md + 0xB8u);
                            if (uv1Beg != nullptr && uv1End > uv1Beg && ((static_cast<size_t>(uv1End - uv1Beg) & 7u) == 0u)) {
                                out.uv1      = reinterpret_cast<const float*>(uv1Beg);
                                out.uv1Count = static_cast<size_t>(uv1End - uv1Beg) / 8u;
                            }

                            const auto* spans = reinterpret_cast<const uint32_t*>(bBytes + 0xC8u);
                            for (uint32_t li = 0u; li < 22u; ++li) {
                                out.layerStart[li] = spans[li * 2u + 0u];
                                out.layerCount[li] = spans[li * 2u + 1u];
                            }
                            out.valid = (out.uv0Count >= vCnt);
                            ok = out.valid;
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out.valid = false;
        ok = false;
    }
    VibrantPtEndSehProbe();
    return ok;
}

bool TryFetchExistingChunkLocalSeh(void* chunkSrc, int32_t cx, int32_t cz, std::shared_ptr<void>* outLc) noexcept {
    if (chunkSrc == nullptr || outLc == nullptr) return false;
    VibrantPtBeginSehProbe();
    bool ok = false;
    __try {
        void* const* vtbl = *reinterpret_cast<void* const* const*>(chunkSrc);
        if (vtbl != nullptr) {
            auto fn = reinterpret_cast<FnGetExistingChunk>(vtbl[g_Structs.csGetExistingChunkVidx]);
            if (fn != nullptr) {
                const int32_t cpos[2] = { cx, cz };
                fn(chunkSrc, outLc, cpos);
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    VibrantPtEndSehProbe();
    return ok;
}

uint32_t PackSnorm8Normal24(float nx, float ny, float nz) noexcept {
    auto enc = [](float v) noexcept -> uint32_t {
        const int s = static_cast<int>(std::clamp(v, -1.0f, 1.0f) * 127.0f);
        return static_cast<uint32_t>(static_cast<uint8_t>(static_cast<int8_t>(s)));
    };
    return enc(nx) | (enc(ny) << 8u) | (enc(nz) << 16u);
}

void HarvestTerrainMeshFromTessellatorSafe(const ActiveBuildAoCtx& ctx, void* tessellator) noexcept {
    RawMeshView mv{};
    if (!TryExtractRawMeshViewSeh(ctx.builder, tessellator, mv) || !mv.valid) {
        return;
    }

    void* chunkSrc = g_ActiveDimChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_FallbackChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_LatestChunkSource.load(std::memory_order_acquire);
    std::shared_ptr<void> lcC;
    const void* stor0 = nullptr;
    const void* stor1 = nullptr;
    if (chunkSrc != nullptr && TryFetchExistingChunkLocalSeh(chunkSrc, ctx.cx, ctx.cz, &lcC) && lcC) {
        int32_t minY = -64;
        stor0 = ResolveSubChunkStorage(lcC.get(), ctx.cy, g_Structs, minY, 0u);
        stor1 = ResolveSubChunkStorage(lcC.get(), ctx.cy, g_Structs, minY, 1u);
    }

    const uint32_t vPerPrim  = (mv.primMode == 1u) ? 4u : 3u;
    const size_t   primCount = mv.vertCount / vPerPrim;
    if (primCount == 0u) return;

    std::vector<terrain::TerrainQuad> quads;
    quads.reserve(primCount + primCount / 4u);
    float    minY    = 16.0f;
    float    maxY    = 0.0f;
    uint32_t scFlags = 0u;

    uint32_t layersMask = 0u;
    for (uint32_t li = 0u; li < 22u; ++li) {
        if (mv.layerCount[li] > 0u) layersMask |= (1u << li);
    }

    auto sampleVoxelInfo = [&](float cx, float cy, float cz, float nx, float ny, float nz, bool preferFront) noexcept -> CachedBlockInfo {
        if (stor0 == nullptr && stor1 == nullptr) return CachedBlockInfo{};
        auto lookupAt = [&](float px, float py, float pz) noexcept -> CachedBlockInfo {
            const int bx = std::clamp(static_cast<int>(std::floor(px)), 0, 15);
            const int by = std::clamp(static_cast<int>(std::floor(py)), 0, 15);
            const int bz = std::clamp(static_cast<int>(std::floor(pz)), 0, 15);
            const uint16_t idx = static_cast<uint16_t>((bx << 8) | (bz << 4) | by);
            if (stor0 != nullptr) {
                if (const void* blk = SafeGetElement(stor0, idx, g_Structs.scsGetElementVidx)) {
                    const CachedBlockInfo bi = ClassifyBlockRaw(blk, g_Structs);
                    if (bi.voxelClass != 0u) return bi;
                }
            }
            if (stor1 != nullptr) {
                if (const void* blk = SafeGetElement(stor1, idx, g_Structs.scsGetElementVidx)) {
                    const CachedBlockInfo bi = ClassifyBlockRaw(blk, g_Structs);
                    if (bi.voxelClass != 0u) return bi;
                }
            }
            return CachedBlockInfo{};
        };
        // Flush alpha-test decals (glow_lichen, leaf_litter, waterlily, vines) sit 0.01m off a solid block;
        // probe +normal first so we classify the decal itself instead of the wall/floor behind it.
        if (preferFront) {
            const CachedBlockInfo fbi = lookupAt(cx + nx * 0.02f, cy + ny * 0.02f, cz + nz * 0.02f);
            const CachedBlockInfo bbi = lookupAt(cx - nx * 0.02f, cy - ny * 0.02f, cz - nz * 0.02f);
            auto isDecalOrFlora = [](const CachedBlockInfo& v) noexcept {
                return (v.voxelClass == 6u || v.voxelClass == 7u || v.voxelClass == 2u || v.isEmissive != 0u);
            };
            if (isDecalOrFlora(fbi)) return fbi;
            if (isDecalOrFlora(bbi)) return bbi;
            return (fbi.voxelClass != 0u) ? fbi : bbi;
        }
        CachedBlockInfo bi = lookupAt(cx - nx * 0.02f, cy - ny * 0.02f, cz - nz * 0.02f);
        if (bi.voxelClass == 0u) {
            bi = lookupAt(cx + nx * 0.02f, cy + ny * 0.02f, cz + nz * 0.02f);
        }
        return bi;
    };
    auto sampleLiquidLayer1 = [&](float cx, float cy, float cz, float nx, float ny, float nz) noexcept -> CachedBlockInfo {
        if (stor1 == nullptr) return CachedBlockInfo{};
        auto lookupL1 = [&](float px, float py, float pz) noexcept -> CachedBlockInfo {
            const int bx = std::clamp(static_cast<int>(std::floor(px)), 0, 15);
            const int by = std::clamp(static_cast<int>(std::floor(py)), 0, 15);
            const int bz = std::clamp(static_cast<int>(std::floor(pz)), 0, 15);
            const uint16_t idx = static_cast<uint16_t>((bx << 8) | (bz << 4) | by);
            if (const void* blk = SafeGetElement(stor1, idx, g_Structs.scsGetElementVidx)) {
                return ClassifyBlockRaw(blk, g_Structs);
            }
            return CachedBlockInfo{};
        };
        CachedBlockInfo liq = lookupL1(cx - nx * 0.02f, cy - ny * 0.02f, cz - nz * 0.02f);
        if (liq.voxelClass == 0u) {
            liq = lookupL1(cx + nx * 0.02f, cy + ny * 0.02f, cz + nz * 0.02f);
        }
        return liq;
    };

    uint32_t curLayer = 0u;
    bool loggedSample = false;
    float sP0[3]{}, sUv0[2]{}, sUv2[2]{}, sDUv0[2]{}, sDUv2[2]{}, sN[3]{};
    uint32_t sCol = 0xFFFFFFFFu;
    float sUv1[2]{};

    for (size_t qi = 0u; qi < primCount; ++qi) {
        const uint32_t idxPos = static_cast<uint32_t>(qi * ((vPerPrim == 4u) ? 6u : 3u));
        if (curLayer >= 22u || mv.layerCount[curLayer] == 0u ||
            idxPos < mv.layerStart[curLayer] || idxPos >= (mv.layerStart[curLayer] + mv.layerCount[curLayer])) {
            for (uint32_t li = 0u; li < 22u; ++li) {
                if (mv.layerCount[li] > 0u && idxPos >= mv.layerStart[li] && idxPos < (mv.layerStart[li] + mv.layerCount[li])) {
                    curLayer = li;
                    break;
                }
            }
        }

        const size_t b0 = qi * vPerPrim;
        const size_t b1 = b0 + 1u;
        const size_t b2 = b0 + 2u;
        const size_t b3 = (vPerPrim == 4u) ? (b0 + 3u) : b2;

        const float p0[3] = { mv.positions[b0 * 3u + 0u], mv.positions[b0 * 3u + 1u], mv.positions[b0 * 3u + 2u] };
        const float p1[3] = { mv.positions[b1 * 3u + 0u], mv.positions[b1 * 3u + 1u], mv.positions[b1 * 3u + 2u] };
        const float p2[3] = { mv.positions[b2 * 3u + 0u], mv.positions[b2 * 3u + 1u], mv.positions[b2 * 3u + 2u] };
        const float p3[3] = { mv.positions[b3 * 3u + 0u], mv.positions[b3 * 3u + 1u], mv.positions[b3 * 3u + 2u] };

        const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
        const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
        float nx = e1y * e2z - e1z * e2y;
        float ny = e1z * e2x - e1x * e2z;
        float nz = e1x * e2y - e1y * e2x;
        const float nLenSq = nx * nx + ny * ny + nz * nz;
        if (nLenSq < 1e-10f) continue;
        const float invN = 1.0f / std::sqrt(nLenSq);
        nx *= invN; ny *= invN; nz *= invN;

        const float qcx = 0.25f * (p0[0] + p1[0] + p2[0] + p3[0]);
        const float qcy = 0.25f * (p0[1] + p1[1] + p2[1] + p3[1]);
        const float qcz = 0.25f * (p0[2] + p1[2] + p2[2] + p3[2]);

        minY = std::min(minY, std::min(std::min(p0[1], p1[1]), std::min(p2[1], p3[1])));
        maxY = std::max(maxY, std::max(std::max(p0[1], p1[1]), std::max(p2[1], p3[1])));

        // Authoritative Mojang RenderChunk alpha-test TerrainLayers (7=single-sided leaves/cutout, 8..12=double-sided flora/leaf_litter/lilypads)
        const bool rawLayerAlphaTest = (curLayer == 7u || curLayer == 8u || curLayer == 9u || curLayer == 10u || curLayer == 11u || curLayer == 12u);
        const CachedBlockInfo info = sampleVoxelInfo(qcx, qcy, qcz, nx, ny, nz, rawLayerAlphaTest);
        const uint8_t ipbr = info.ipbrClass;
        const bool isGlass      = (info.voxelClass == 5u) || (info.voxelClass == 3u && info.transTintId > 0u);
        const bool isClearGlass = isGlass && (info.transTintId == 17u);
        const bool isPortal     = (ipbr == 4u);
        bool isWater            = (info.voxelClass == 3u && info.transTintId == 0u);
        if (!isWater && !isGlass && !isPortal && curLayer == 3u) {
            // Waterlogged stairs/slabs/fences/walls: stor0 holds the solid block while stor1 holds water on Blend layer 3.
            const CachedBlockInfo liq = sampleLiquidLayer1(qcx, qcy, qcz, nx, ny, nz);
            if (liq.voxelClass == 3u && liq.transTintId == 0u) {
                isWater = true;
            }
        }
        const bool isFoliage    = (info.voxelClass == 2u) || (info.voxelClass == 6u && ipbr != 36u);
        const bool isTileCutout = (!isWater && !isGlass && !isPortal && info.voxelClass != 1u &&
                                   ((info.tileFlags & BEDROCK_TILE_FLAG_ALPHA_CUTOUT) != 0u));
        const bool isLayerAlpha = (!isWater && !isGlass && !isPortal) && rawLayerAlphaTest;
        const bool isCutout     = (info.voxelClass == 2u || info.voxelClass == 6u || info.voxelClass == 7u || isTileCutout || isLayerAlpha);

        if (isWater)  scFlags |= terrain::kSubchunkFlagHasWater;
        if (isGlass || isPortal) scFlags |= terrain::kSubchunkFlagHasGlass;
        if (isCutout) scFlags |= terrain::kSubchunkFlagHasCutout;

        const uint32_t rawCol = (b0 < mv.colorCount) ? mv.colors[b0] : 0xFFFFFFFFu;
        const float ax = std::fabs(nx), ay = std::fabs(ny), az = std::fabs(nz);
        const float faceShade = (ay >= ax && ay >= az) ? ((ny >= 0.0f) ? 1.0f : 0.5f)
                              : ((az >= ax) ? 0.8f : 0.6f);
        const float invShade = 1.0f / faceShade;
        const float cr = std::min(static_cast<float>(rawCol & 0xFFu) * (1.0f / 255.0f) * invShade, 1.0f);
        const float cg = std::min(static_cast<float>((rawCol >> 8u) & 0xFFu) * (1.0f / 255.0f) * invShade, 1.0f);
        const float cb = std::min(static_cast<float>((rawCol >> 16u) & 0xFFu) * (1.0f / 255.0f) * invShade, 1.0f);
        const float minC = std::min(cr, std::min(cg, cb));
        const float maxC = std::max(cr, std::max(cg, cb));
        uint32_t tintRgb24 = 0xFFFFFFu;
        if (minC < 0.93f || (maxC - minC) > 0.04f) {
            const uint32_t ir = static_cast<uint32_t>(std::clamp(cr, 0.0f, 1.0f) * 255.0f + 0.5f);
            const uint32_t ig = static_cast<uint32_t>(std::clamp(cg, 0.0f, 1.0f) * 255.0f + 0.5f);
            const uint32_t ib = static_cast<uint32_t>(std::clamp(cb, 0.0f, 1.0f) * 255.0f + 0.5f);
            tintRgb24 = (ir << 16u) | (ig << 8u) | ib;
        }

        uint8_t skyLight4 = 15u;
        if (b0 < mv.uv1Count) {
            const float u1y = mv.uv1[b0 * 2u + 1u];
            if (u1y >= 0.0f && u1y <= 1.0f) {
                // Verified via [TRACK1_HARVEST]: raw pre-packed mUV1 stores (blockLight<<4 | skyLight) in q16
                // (e.g. outdoor top faces = 0x5F/0x3F -> sky=15; underground/ceilings = 0x70 -> sky=0).
                const uint32_t q16 = static_cast<uint32_t>(u1y * 65535.0f + 0.5f);
                const uint32_t skyNib = q16 & 15u;
                skyLight4 = (q16 <= 512u) ? static_cast<uint8_t>(skyNib)
                                          : static_cast<uint8_t>(std::clamp(static_cast<int>(u1y * 16.0f + 0.1f), 0, 15));
            }
        }

        const uint16_t faceTileId = (ny > 0.5f) ? info.topTileId : ((ny < -0.5f) ? info.bottomTileId : info.sideTileId);
        const bool faceHasMers = (faceTileId > 0u) && !isWater && !isGlass &&
                                 ((ny > 0.5f) ? ((info.tileFlags & BEDROCK_TILE_FLAG_TOP_MERS) != 0u)
                                              : ((ny < -0.5f) ? ((info.tileFlags & BEDROCK_TILE_FLAG_BOTTOM_MERS) != 0u)
                                                              : ((info.tileFlags & BEDROCK_TILE_FLAG_SIDE_MERS) != 0u)));
        uint8_t qFlags = 0u;
        if (isCutout)    qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagCutout);
        if (isWater)     qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagWater);
        if (isFoliage)   qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagFoliage);
        if (isGlass)     qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagGlass);
        if (faceHasMers) qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagHasMers);
        if (tintRgb24 != 0xFFFFFFu) qFlags |= static_cast<uint8_t>(terrain::kTerrainQuadFlagBiomeTint);

        uint8_t extraFlags8 = static_cast<uint8_t>(
            terrain::kTerrainQuadExtraModelUv | ((terrain::kModelUvLiveAtlas & 0x1Fu) << 2u)
        );
        if ((info.surfaceExtraFlags & terrain::kTerrainQuadExtraSparkle) != 0u) {
            extraFlags8 |= static_cast<uint8_t>(terrain::kTerrainQuadExtraSparkle);
        }
        if (isClearGlass) {
            // Bit 0 (TQUAD_EXTRA_ALPHA_TINT) is guarded by !TQUAD_FLAG_GLASS in PSTerrain, cleanly marking clear glass.
            extraFlags8 |= static_cast<uint8_t>(terrain::kTerrainQuadExtraAlphaTint);
        } else if ((info.surfaceExtraFlags & terrain::kTerrainQuadExtraAlphaTint) != 0u && ay < 0.5f) {
            extraFlags8 |= static_cast<uint8_t>(terrain::kTerrainQuadExtraAlphaTint);
        }

        const uint8_t matId = (ay > 0.5f) ? info.matIdTop : info.matIdSide;
        uint8_t rough8 = 204u;
        uint8_t metal4 = 0u;
        uint8_t emis4  = 0u;
        uint8_t sss4   = 0u;
        if (isWater) {
            rough8 = 14u;
        } else if (isGlass) {
            rough8 = isClearGlass ? 16u : 22u;
        } else if (isFoliage || ipbr == 1u || ipbr == 64u) {
            rough8 = 204u; sss4 = 10u;
        } else if (ipbr == 28u || ipbr == 30u || matId == 11u || matId == 24u || matId == 25u || matId == 54u || matId == 56u || matId == 57u || matId == 58u) {
            metal4 = 13u; rough8 = 64u;
        } else if (ipbr == 31u || ipbr == 32u) {
            rough8 = 72u;
        } else if (ipbr == 38u) {
            rough8 = 178u;
        } else if (ipbr == 39u || ipbr == 60u) {
            rough8 = 246u;
        } else if (isPortal) {
            rough8 = 64u;
        }
        // Decouple emis4 from metal/foliage branches; let per-texel MERS or shader gating drive patterned emitters
        // (enchanting_table/sculk=11, firefly_bush/ender_chest=13, torch, lantern, bulbs, brewing_stand, campfires).
        const bool isPatternedEmitter = (ipbr == 11u || ipbr == 13u || ipbr == 26u);
        const bool isPartialMersEmitter = isPatternedEmitter || (faceHasMers &&
            (ipbr == 14u || ipbr == 15u || ipbr == 17u || ipbr == 18u ||
             ipbr == 19u || ipbr == 20u || ipbr == 21u || ipbr == 54u ||
             ipbr == 55u || ipbr == 62u));
        if (!isWater && !isGlass) {
            if (isPortal) {
                emis4 = 15u;
            } else if (ipbr == 37u) {
                emis4 = 4u;
            } else if (info.isEmissive != 0u && !isPartialMersEmitter) {
                emis4 = 15u;
                if (metal4 == 0u) rough8 = 96u;
            }
        }
        {
            static std::atomic<uint32_t> sPortalDiag{ 0u }, sGlassDiag{ 0u }, sCutDiag{ 0u };
            const bool logP = isPortal && (sPortalDiag.fetch_add(1u, std::memory_order_relaxed) < 3u);
            const bool logG = isGlass && (sGlassDiag.fetch_add(1u, std::memory_order_relaxed) < 3u);
            const bool logC = (info.voxelClass == 6u) && (sCutDiag.fetch_add(1u, std::memory_order_relaxed) < 3u);
            if ((logP || logG || logC) && g_LogFn != nullptr) {
                char mbuf[280]{};
                std::snprintf(mbuf, sizeof(mbuf),
                    "[TRACK1_MAT_DIAG] kind=%s sub=(%d,%d,%d) layer=%u vcls=%u ipbr=%u tint=%u clr=%d em=%u tile=%u/%u cut=%d tf=0x%02X col=0x%08X",
                    logP ? "portal" : (logG ? "glass" : "flora6"), ctx.cx, ctx.cy, ctx.cz,
                    curLayer, static_cast<unsigned>(info.voxelClass), static_cast<unsigned>(ipbr),
                    static_cast<unsigned>(info.transTintId), isClearGlass ? 1 : 0,
                    static_cast<unsigned>(emis4), static_cast<unsigned>(info.topTileId),
                    static_cast<unsigned>(info.sideTileId), isCutout ? 1 : 0,
                    static_cast<unsigned>(info.tileFlags), rawCol);
                g_LogFn(mbuf);
            }
        }
        if (info.shapeKind == 19u && info.shapeMeta == 4u && !isWater && !isGlass && !isCutout) {
            sss4 = 12u;
        }

        // Verified via [TRACK1_HARVEST]: raw mUV0 before Tessellator::end is exact [0..1] atlas.terrain UV
        // (1/64 x 1/64 on vanilla 1024x1024; 1/128 x 1/64 on Actions & Stuff 2048x1024).
        const float du0 = mv.uv0[b0 * 2u + 0u], dv0 = mv.uv0[b0 * 2u + 1u];
        const float du1 = mv.uv0[b1 * 2u + 0u], dv1 = mv.uv0[b1 * 2u + 1u];
        const float du2 = mv.uv0[b2 * 2u + 0u], dv2 = mv.uv0[b2 * 2u + 1u];
        const float du3 = mv.uv0[b3 * 2u + 0u], dv3 = mv.uv0[b3 * 2u + 1u];
        const uint32_t uv0 = terrain::PackQuadUv16(du0, dv0);
        const uint32_t uv1 = terrain::PackQuadUv16(du1, dv1);
        const uint32_t uv2 = terrain::PackQuadUv16(du2, dv2);
        const uint32_t uv3 = terrain::PackQuadUv16(du3, dv3);

        if (!loggedSample) {
            loggedSample = true;
            sP0[0] = p0[0]; sP0[1] = p0[1]; sP0[2] = p0[2];
            sUv0[0] = mv.uv0[b0 * 2u + 0u]; sUv0[1] = mv.uv0[b0 * 2u + 1u];
            sUv2[0] = mv.uv0[b2 * 2u + 0u]; sUv2[1] = mv.uv0[b2 * 2u + 1u];
            sDUv0[0] = du0; sDUv0[1] = dv0; sDUv2[0] = du2; sDUv2[1] = dv2;
            sN[0] = nx; sN[1] = ny; sN[2] = nz;
            sCol = rawCol;
            if (b0 < mv.uv1Count) { sUv1[0] = mv.uv1[b0 * 2u + 0u]; sUv1[1] = mv.uv1[b0 * 2u + 1u]; }
        }

        const uint32_t norm24 = PackSnorm8Normal24(nx, ny, nz);
        quads.push_back(terrain::PackExactTerrainQuad(
            p0, p3, p2, p1, norm24, qFlags, faceTileId,
            rough8, emis4, metal4, tintRgb24, sss4, skyLight4,
            static_cast<uint16_t>(matId), ipbr, extraFlags8,
            uv0, uv3, uv2, uv1
        ));

        if (isCutout || isFoliage || isWater || isGlass || isPortal) {
            const uint32_t backNorm24 = PackSnorm8Normal24(-nx, -ny, -nz);
            quads.push_back(terrain::PackExactTerrainQuad(
                p0, p1, p2, p3, backNorm24, qFlags, faceTileId,
                rough8, emis4, metal4, tintRgb24, sss4, skyLight4,
                static_cast<uint16_t>(matId), ipbr, extraFlags8,
                uv0, uv1, uv2, uv3
            ));
        }
    }

    if (minY > maxY) { minY = 0.0f; maxY = 16.0f; }
    minY = std::clamp(minY, -0.125f, 16.125f);
    maxY = std::clamp(maxY, minY + 0.05f, 16.125f);

    if (hook::SimpleGBufferFrontend::Instance().QueueHarvestedSubchunkQuads(
            dxr::SubchunkKey{ ctx.cx, ctx.cy, ctx.cz }, std::move(quads), minY, maxY, scFlags, 0ull)) {
        const uint32_t cnt = g_Track1HarvestCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (g_LogFn != nullptr && g_Track1HarvestLogs.fetch_add(1u, std::memory_order_relaxed) < 6u) {
            char hbuf[320]{};
            std::snprintf(
                hbuf, sizeof(hbuf),
                "[TRACK1_HARVEST] #%u sub=(%d,%d,%d) prims=%zu layers=0x%06X uv0=(%.4f,%.4f..%.4f,%.4f) uv1=(%.5f,%.5f) col=0x%08X n=%.1f,%.1f,%.1f",
                cnt, ctx.cx, ctx.cy, ctx.cz, primCount, layersMask,
                sUv0[0], sUv0[1], sUv2[0], sUv2[1], sUv1[0], sUv1[1], sCol, sN[0], sN[1], sN[2]
            );
            g_LogFn(hbuf);
        }
    }
}

bool BuildSubchunkMeshFromChunks(
    const std::shared_ptr<void>& lcC,
    const std::shared_ptr<void>& lcPX,
    const std::shared_ptr<void>& lcNX,
    const std::shared_ptr<void>& lcPZ,
    const std::shared_ptr<void>& lcNZ,
    const SubchunkKey&           key,
    const BedrockStructOffsets&  st,
    BridgeSubchunkMesh&          outMesh
) noexcept {
    if (!lcC) return false;

    int32_t minY = -64;
    const void* storC       = ResolveSubChunkStorage(lcC.get(), key.cy, st, minY, 0u);
    const void* storCExtra  = ResolveSubChunkStorage(lcC.get(), key.cy, st, minY, 1u);
    if (storC == nullptr && storCExtra == nullptr) {
        std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
        g_BuiltStorPtr[key] = nullptr;
        return true;
    }

    int32_t dummyMin = 0;
    const void* storPY = ResolveSubChunkStorage(lcC.get(),  key.cy + 1, st, dummyMin);
    const void* storNY = ResolveSubChunkStorage(lcC.get(),  key.cy - 1, st, dummyMin);
    const void* storPX = ResolveSubChunkStorage(lcPX.get(), key.cy,     st, dummyMin);
    const void* storNX = ResolveSubChunkStorage(lcNX.get(), key.cy,     st, dummyMin);
    const void* storPZ = ResolveSubChunkStorage(lcPZ.get(), key.cy,     st, dummyMin);
    const void* storNZ = ResolveSubChunkStorage(lcNZ.get(), key.cy,     st, dummyMin);

    outMesh.cx        = key.cx;
    outMesh.cy        = key.cy;
    outMesh.cz        = key.cz;
    outMesh.origin[0] = static_cast<float>(key.cx * 16);
    outMesh.origin[1] = static_cast<float>(key.cy * 16);
    outMesh.origin[2] = static_cast<float>(key.cz * 16);
    outMesh.urgent    = true;

    CachedBlockInfo grid[16][16][16]{};
    uint8_t ipbrSlice[4096]{};
    bool waterloggedGrid[16][16][16]{};
    struct PendingEmitterVoxel {
        int             x;
        int             y;
        int             z;
        CachedBlockInfo info;
    };
    std::vector<PendingEmitterVoxel> pendingEmitters;
    bool anySolid = false;

    for (int x = 0; x < 16; ++x) {
        for (int z = 0; z < 16; ++z) {
            for (int y = 0; y < 16; ++y) {
                const uint16_t idx = static_cast<uint16_t>((x << 8) | (z << 4) | y);
                const void* blk = (storC != nullptr) ? SafeGetElement(storC, idx, st.scsGetElementVidx) : nullptr;
                if (blk != nullptr) {
                    const CachedBlockInfo info = ClassifyBlockRaw(blk, st);
                    grid[x][y][z] = info;
                    ipbrSlice[(z << 8) | (y << 4) | x] = info.ipbrClass;
                    if (info.voxelClass != 0u) anySolid = true;
                    if (info.isEmissive != 0u) {
                        pendingEmitters.push_back(PendingEmitterVoxel{ x, y, z, info });
                    }
                }
                if (storCExtra != nullptr && grid[x][y][z].voxelClass != 3u) {
                    const void* blk1 = SafeGetElement(storCExtra, idx, st.scsGetElementVidx);
                    if (blk1 != nullptr && ClassifyBlockRaw(blk1, st).voxelClass == 3u) {
                        waterloggedGrid[x][y][z] = true;
                        if (ipbrSlice[(z << 8) | (y << 4) | x] == 0u) {
                            ipbrSlice[(z << 8) | (y << 4) | x] = 2u;
                        }
                        anySolid = true;
                    }
                }
            }
        }
    }

    {
        // w54/v2-1A: Thread-safe CPU slice cache & +/-7 local toroidal upload
        std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
        VoxelSlice4K& vs = g_VoxelSliceCache[key];
        std::memcpy(vs.data, ipbrSlice, 4096u);
        TrySubmitLocalVoxelSliceLocked(key, vs.data, true);
        g_BuiltStorPtr[key] = storC;
    }

    auto sampleNeighborInfo = [&](int nx, int ny, int nz) noexcept -> CachedBlockInfo {
        if (nx >= 0 && nx < 16 && ny >= 0 && ny < 16 && nz >= 0 && nz < 16) {
            return grid[nx][ny][nz];
        }
        const void* targetStor = nullptr;
        int lx = nx, ly = ny, lz = nz;
        if (nx < 0)       { targetStor = storNX; lx = 15; }
        else if (nx >= 16){ targetStor = storPX; lx = 0; }
        else if (ny < 0)  { targetStor = storNY; ly = 15; }
        else if (ny >= 16){ targetStor = storPY; ly = 0; }
        else if (nz < 0)  { targetStor = storNZ; lz = 15; }
        else if (nz >= 16){ targetStor = storPZ; lz = 0; }
        if (targetStor == nullptr) {
            // w39j2: Treat horizontal boundary as solid ONLY when the neighbor LevelChunk is actually unloaded.
            // Loaded all-air neighbor subchunks (lc* != nullptr, stor* == nullptr) return air so chunk-border walls stay intact.
            const bool nbChunkUnloaded =
                (nx < 0 && !lcNX) || (nx >= 16 && !lcPX) ||
                (nz < 0 && !lcNZ) || (nz >= 16 && !lcPZ);
            if (nbChunkUnloaded) {
                CachedBlockInfo solidBorder{};
                solidBorder.voxelClass = 1u;
                return solidBorder;
            }
            return {};
        }
        const uint16_t idx = static_cast<uint16_t>((lx << 8) | (lz << 4) | ly);
        return ClassifyBlockRaw(SafeGetElement(targetStor, idx, st.scsGetElementVidx), st);
    };
    auto sampleNeighborClass = [&](int nx, int ny, int nz) noexcept -> uint8_t {
        return sampleNeighborInfo(nx, ny, nz).voxelClass;
    };

    static constexpr int kDirs[6][3] = {
        { 0,  1,  0 }, { 0, -1,  0 },
        { 1,  0,  0 }, {-1,  0,  0 },
        { 0,  0,  1 }, { 0,  0, -1 },
    };
    static constexpr int kStairBack[4][2] = { {1, 0}, {-1, 0}, {0, 1}, {0, -1} };

    if (pendingEmitters.size() > 1u) std::stable_partition(pendingEmitters.begin(), pendingEmitters.end(), [](const PendingEmitterVoxel& pe) noexcept { return ((pe.info.blockTypeId >> 24u) & 7u) != 3u; });
    for (const auto& pe : pendingEmitters) {
        const int x = pe.x, y = pe.y, z = pe.z;
        const CachedBlockInfo& info = pe.info;
        uint32_t packedId = info.blockTypeId;
        if ((packedId & abi::kEmitterFlagSolidCube) != 0u) {
            uint8_t openFaceMask = 0u;
            for (int d = 0; d < 6; ++d) {
                if (sampleNeighborClass(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]) != 1u) {
                    openFaceMask |= static_cast<uint8_t>(1u << d);
                }
            }
            if (openFaceMask == 0u) {
                continue; // Skip completely encased solid emitter (zero corner leaks + fewer wasted emitters)
            }
            packedId = (packedId & ~abi::kEmitterOpenFaceMaskBits) | static_cast<uint32_t>(openFaceMask & 0x3Fu);
        }
        BridgeEmissiveLight l{};
        float ox = 0.5f, oy = info.isSmallEmit ? 0.62f : 0.50f, oz = 0.5f;
        if (info.shapeKind == 8u && info.shapeMeta >= 1u && info.shapeMeta <= 4u) {
            oy = 0.76f;
            if (info.shapeMeta == 1u) ox = 0.72f;
            else if (info.shapeMeta == 2u) ox = 0.28f;
            else if (info.shapeMeta == 3u) oz = 0.72f;
            else if (info.shapeMeta == 4u) oz = 0.28f;
        } else if (info.shapeKind == 9u) {
            oy = (info.shapeMeta != 0u) ? 0.4375f : 0.3125f;
        }
        l.position[0] = outMesh.origin[0] + static_cast<float>(x) + ox;
        l.position[1] = outMesh.origin[1] + static_cast<float>(y) + oy;
        l.position[2] = outMesh.origin[2] + static_cast<float>(z) + oz;
        l.radius      = info.radius;
        l.radiance[0] = info.radiance[0];
        l.radiance[1] = info.radiance[1];
        l.radiance[2] = info.radiance[2];
        l.blockTypeId = packedId;
        outMesh.emissiveLights.push_back(l);

        // Secondary soft carpet-colored surrounding spill when a buried emitter sits directly beneath a carpet/moss carpet
        const CachedBlockInfo nbUp = sampleNeighborInfo(x, y + 1, z);
        if (nbUp.shapeKind == 19u && nbUp.shapeMeta == 4u) {
            const uint32_t cRgb = (nbUp.packTopRgb24 != 0u) ? nbUp.packTopRgb24 : ((nbUp.packSideRgb24 != 0u) ? nbUp.packSideRgb24 : 0x80A848u);
            auto linCh = [](uint32_t ch) noexcept -> float {
                const float s = static_cast<float>(ch & 0xFFu) * (1.0f / 255.0f);
                return std::clamp(std::pow(s, 2.2f), 0.08f, 1.0f);
            };
            BridgeEmissiveLight spill{};
            spill.position[0] = outMesh.origin[0] + static_cast<float>(x) + 0.5f;
            spill.position[1] = outMesh.origin[1] + static_cast<float>(y) + 1.12f;
            spill.position[2] = outMesh.origin[2] + static_cast<float>(z) + 0.5f;
            spill.radius      = std::min(info.radius * 0.55f, 5.5f);
            spill.radiance[0] = info.radiance[0] * linCh(cRgb >> 16u) * 0.45f;
            spill.radiance[1] = info.radiance[1] * linCh(cRgb >> 8u)  * 0.45f;
            spill.radiance[2] = info.radiance[2] * linCh(cRgb)        * 0.45f;
            spill.blockTypeId = packedId & ~abi::kEmitterFlagSolidCube;
            outMesh.emissiveLights.push_back(spill);
        }
    }
    if (!anySolid && outMesh.emissiveLights.empty()) {
        return true; // Empty subchunk (still valid, clears stale mesh if any)
    }

    // Read 3D biomes across center + 4 cardinal neighbor chunks and apply Mojang-exact 5x5 block box blend
    // so grass, foliage, and trees transition smoothly across biome borders (eliminates harsh 4x4 block squares!).
    const int32_t biomeSampleY = key.cy * 16 + 8;
    LiveBiomePalette subBiomeQuarts[16]{};
    TryReadChunk3dBiomeQuartsSafe(lcC.get(), st, biomeSampleY, subBiomeQuarts);
    LiveBiomePalette nbQuartsPX[16]{}, nbQuartsNX[16]{}, nbQuartsPZ[16]{}, nbQuartsNZ[16]{};
    const bool hasBioPX = lcPX && TryReadChunk3dBiomeQuartsSafe(lcPX.get(), st, biomeSampleY, nbQuartsPX);
    const bool hasBioNX = lcNX && TryReadChunk3dBiomeQuartsSafe(lcNX.get(), st, biomeSampleY, nbQuartsNX);
    const bool hasBioPZ = lcPZ && TryReadChunk3dBiomeQuartsSafe(lcPZ.get(), st, biomeSampleY, nbQuartsPZ);
    const bool hasBioNZ = lcNZ && TryReadChunk3dBiomeQuartsSafe(lcNZ.get(), st, biomeSampleY, nbQuartsNZ);

    auto sampleRawBlockBiome = [&](int bx, int bz) noexcept -> const LiveBiomePalette& {
        if (bx < 0) {
            const int cz = std::clamp(bz, 0, 15);
            return hasBioNX ? nbQuartsNX[((cz >> 2) * 4) + 3] : subBiomeQuarts[((cz >> 2) * 4) + 0];
        }
        if (bx >= 16) {
            const int cz = std::clamp(bz, 0, 15);
            return hasBioPX ? nbQuartsPX[((cz >> 2) * 4) + 0] : subBiomeQuarts[((cz >> 2) * 4) + 3];
        }
        if (bz < 0) {
            const int cx = std::clamp(bx, 0, 15);
            return hasBioNZ ? nbQuartsNZ[(3 * 4) + (cx >> 2)] : subBiomeQuarts[(0 * 4) + (cx >> 2)];
        }
        if (bz >= 16) {
            const int cx = std::clamp(bx, 0, 15);
            return hasBioPZ ? nbQuartsPZ[(0 * 4) + (cx >> 2)] : subBiomeQuarts[(3 * 4) + (cx >> 2)];
        }
        return subBiomeQuarts[((bz >> 2) * 4) + (bx >> 2)];
    };

    LiveBiomePalette smoothBiomeGrid[16][16]{};
    for (int bz = 0; bz < 16; ++bz) {
        for (int bx = 0; bx < 16; ++bx) {
            uint32_t sGr = 0u, sGg = 0u, sGb = 0u;
            uint32_t sFr = 0u, sFg = 0u, sFb = 0u;
            for (int dz = -2; dz <= 2; ++dz) {
                for (int dx = -2; dx <= 2; ++dx) {
                    const LiveBiomePalette& p = sampleRawBlockBiome(bx + dx, bz + dz);
                    sGr += p.gr; sGg += p.gg; sGb += p.gb;
                    sFr += p.fr; sFg += p.fg; sFb += p.fb;
                }
            }
            LiveBiomePalette& outB = smoothBiomeGrid[bx][bz];
            outB.gr = static_cast<uint8_t>((sGr + 12u) / 25u);
            outB.gg = static_cast<uint8_t>((sGg + 12u) / 25u);
            outB.gb = static_cast<uint8_t>((sGb + 12u) / 25u);
            outB.fr = static_cast<uint8_t>((sFr + 12u) / 25u);
            outB.fg = static_cast<uint8_t>((sFg + 12u) / 25u);
            outB.fb = static_cast<uint8_t>((sFb + 12u) / 25u);
            outB.waterTintIdx = subBiomeQuarts[((bz >> 2) * 4) + (bx >> 2)].waterTintIdx;
        }
    }

    auto resolveDoorBoundsMeta = [&](int x, int y, int z, uint8_t rawMeta) noexcept -> uint8_t {
        const bool isUpper = (rawMeta & 16u) != 0u;
        const CachedBlockInfo comp = sampleNeighborInfo(x, isUpper ? (y - 1) : (y + 1), z);
        const bool hasComp = (comp.shapeKind == 21u) && (comp.voxelClass == 4u || comp.voxelClass == 7u);
        // Lower half carries authoritative dir + open_bit; upper half carries door_hinge_bit (combine safely).
        const uint8_t lowerMeta = isUpper ? (hasComp ? comp.shapeMeta : rawMeta) : rawMeta;
        const uint8_t upperMeta = isUpper ? rawMeta : (hasComp ? comp.shapeMeta : rawMeta);
        uint8_t cw = static_cast<uint8_t>(lowerMeta & 3u);
        const bool open  = (lowerMeta & 4u) != 0u;
        const bool hinge = ((lowerMeta | upperMeta) & 8u) != 0u;
        if (open) {
            cw = static_cast<uint8_t>((cw + (hinge ? 3u : 1u)) & 3u);
        }
        static constexpr uint8_t kCwToBounds[4] = { 0u, 2u, 1u, 3u };
        return static_cast<uint8_t>(8u | kCwToBounds[cw]);
    };

    for (int x = 0; x < 16; ++x) {
        for (int y = 0; y < 16; ++y) {
            for (int z = 0; z < 16; ++z) {
                const CachedBlockInfo& c = grid[x][y][z];
                if (c.voxelClass == 0u) continue;
                const LiveBiomePalette& bPal = smoothBiomeGrid[x][z];
                const float packTopPref  = (c.voxelClass != 3u && c.voxelClass != 5u) ? EncodePackRgb15UvPrefix(c.packTopRgb24, c.packTintMode, bPal) : 0.0f;
                const float packSidePref = (c.voxelClass != 3u && c.voxelClass != 5u)
                    ? EncodePackRgb15UvPrefix(c.packSideRgb24, (c.packTintMode == 1u) ? 0u : c.packTintMode, bPal)
                    : 0.0f;
                const size_t opqStart    = outMesh.opaqueVerts.size();
                const size_t cutStart    = outMesh.cutoutVerts.size();
                const size_t opqIdxStart = outMesh.opaqueIdx.size();
                const size_t cutIdxStart = outMesh.cutoutIdx.size();
                const size_t watIdxStart = outMesh.waterIdx.size();
                auto resolveBiomeTintRgb = [&](uint8_t mode) noexcept -> uint32_t {
                    if (mode == 1u) return (static_cast<uint32_t>(bPal.gr) << 16u) | (static_cast<uint32_t>(bPal.gg) << 8u) | bPal.gb;
                    if (mode == 2u) return (static_cast<uint32_t>(bPal.fr) << 16u) | (static_cast<uint32_t>(bPal.fg) << 8u) | bPal.fb;
                    if (mode == 4u) return 0x619961u; // spruce
                    if (mode == 5u) return 0x80A755u; // birch
                    return 0xFFFFFFu;
                };
                auto appendSliceMeta = [&](
                    const std::vector<BridgeChunkVertex>& verts,
                    const std::vector<uint32_t>&          indices,
                    size_t                                idxStart,
                    std::vector<BridgeSimpleQuadMeta>&    metaOut,
                    uint8_t                               sliceKind // 0=opaque, 1=cutout, 2=water
                ) noexcept {
                    for (size_t qi = idxStart; qi + 5u < indices.size(); qi += 6u) {
                        const uint32_t vi0 = indices[qi];
                        const int8_t ny = (vi0 < verts.size())
                            ? static_cast<int8_t>((verts[vi0].packedNormalFlags >> 8u) & 0xFFu)
                            : 0;
                        const float u0 = (vi0 < verts.size()) ? verts[vi0].uv[0] : 0.0f;

                        BridgeSimpleQuadMeta m{};
                        m.ipbrClass = c.ipbrClass;
                        uint8_t flags = 0u;
                        if (c.skipSimpleRaster != 0u) flags |= (1u << 6); // kSimpleMetaFlagSkipSimpleRaster

                        if (sliceKind == 2u) {
                            const bool isGlass = (u0 < -0.5f);
                            if (isGlass) {
                                flags |= (1u << 4); // kSimpleMetaFlagGlass
                                m.tileId = (ny > 64) ? c.topTileId : ((ny < -64) ? c.bottomTileId : c.sideTileId);
                                if ((c.tileFlags & ((ny > 64) ? BEDROCK_TILE_FLAG_TOP_MERS : ((ny < -64) ? BEDROCK_TILE_FLAG_BOTTOM_MERS : BEDROCK_TILE_FLAG_SIDE_MERS))) != 0u) {
                                    flags |= (1u << 0);
                                }
                                m.tintRgb24 = (m.tileId > 0u) ? 0xFFFFFFu : 0xA8D8EAu;
                                m.tintRgb24 |= (static_cast<uint32_t>(c.surfaceExtraFlags) << 24u);
                            } else {
                                flags |= (1u << 3); // kSimpleMetaFlagWater
                                m.tileId    = 0u;
                                m.tintRgb24 = 0x2D73D2u;
                            }
                        } else {
                            if (sliceKind == 1u) {
                                // Band 5 (u0 >= 8191.5) = procedural thin transmissive sheets (carpets/moss_carpet/1-layer snow):
                                // solid rasterized surface (no alpha-clip), non-opaque in DXR for physical light transmission!
                                if (u0 < 8191.5f) {
                                    flags |= (1u << 2); // kSimpleMetaFlagCutout
                                }
                                if (c.voxelClass == 6u) flags |= (1u << 5); // kSimpleMetaFlagCrossQuad
                                if (c.voxelClass == 2u || c.voxelClass == 6u) flags |= (1u << 7); // kSimpleMetaFlagFoliage
                            }
                            const bool isTop    = (ny > 64);
                            const bool isBottom = (ny < -64);
                            m.tileId = isTop ? c.topTileId : (isBottom ? c.bottomTileId : c.sideTileId);
                            const uint8_t merBit = isTop ? BEDROCK_TILE_FLAG_TOP_MERS : (isBottom ? BEDROCK_TILE_FLAG_BOTTOM_MERS : BEDROCK_TILE_FLAG_SIDE_MERS);
                            if ((c.tileFlags & merBit) != 0u) flags |= (1u << 0); // kSimpleMetaFlagHasMers

                            const bool isGrassBlockSide = ((c.tileFlags & BEDROCK_TILE_FLAG_ALPHA_TINT_SIDE) != 0u);
                            const bool wantAlphaSideTint = (!isTop && !isBottom && isGrassBlockSide);
                            // Tint top, sides, AND bottom faces on all biome-tinted blocks (leaves/flora);
                            // only skip bottom face on grass_block where bottom is untinted dirt!
                            const bool wantTint = isTop
                                ? ((c.tileFlags & BEDROCK_TILE_FLAG_TINT_TOP) != 0u)
                                : ((!isBottom || !isGrassBlockSide) && ((c.tileFlags & BEDROCK_TILE_FLAG_TINT_SIDE) != 0u));
                            if (wantAlphaSideTint) {
                                // Retail grass_side.tga: alpha=1 grayscale grass rim gets biome tint, alpha=0 dirt stays untinted
                                m.ipbrClass = static_cast<uint8_t>((m.ipbrClass & 0x7Fu) | dxr::kSimpleMetaIpbrAlphaTintBit);
                                m.tintRgb24 = resolveBiomeTintRgb(c.packTintMode != 0u ? c.packTintMode : 1u);
                            } else if (wantTint && c.packTintMode != 0u) {
                                flags |= (1u << 1); // kSimpleMetaFlagBiomeTint
                                m.tintRgb24 = resolveBiomeTintRgb(c.packTintMode);
                            } else if (m.tileId > 0u) {
                                m.tintRgb24 = 0xFFFFFFu;
                            } else {
                                const uint32_t pRgb = isTop ? c.packTopRgb24 : c.packSideRgb24;
                                m.tintRgb24 = pRgb;
                            }
                            uint8_t qExtra = c.surfaceExtraFlags;
                            if (c.voxelClass == 4u && c.shapeKind == 9u) {
                                // Lantern body is emitted first (6 quads = 36 indices), top iron cap second (indices >= 36)
                                qExtra |= ((qi - idxStart) >= 36u)
                                    ? static_cast<uint8_t>(terrain::kTerrainQuadExtraLanternCap)
                                    : static_cast<uint8_t>(terrain::kTerrainQuadExtraLanternBody);
                            } else if (c.voxelClass == 4u && c.shapeKind == 24u) {
                                // End rod: purpur base emitted first (36 indices), glowing white shaft second
                                qExtra = static_cast<uint8_t>((qExtra & 0x03u) |
                                    terrain::MakeModelUvExtraFlags(((qi - idxStart) < 36u) ? terrain::kModelUvEndRodBase : terrain::kModelUvEndRod));
                            } else if (c.voxelClass == 4u && c.shapeKind == 25u && (qi - idxStart) >= 36u) {
                                // Lever: base emitted first (36 indices), stick second
                                qExtra = static_cast<uint8_t>((qExtra & 0x03u) |
                                    terrain::MakeModelUvExtraFlags(terrain::kModelUvTorchUnlit));
                            }
                            m.tintRgb24 = (m.tintRgb24 & 0x00FFFFFFu) | (static_cast<uint32_t>(qExtra) << 24u);
                        }
                        m.tileFlags = flags;
                        metaOut.push_back(m);
                    }
                };
                auto tagBlockVerts = [&]() noexcept {
                    if (outMesh.opaqueVerts.size() > opqStart) TagVertsPackRgb(outMesh.opaqueVerts, opqStart, packTopPref, packSidePref);
                    if (outMesh.cutoutVerts.size() > cutStart) TagVertsPackRgb(outMesh.cutoutVerts, cutStart, packTopPref, packSidePref);
                    if (outMesh.opaqueIdx.size() > opqIdxStart) appendSliceMeta(outMesh.opaqueVerts, outMesh.opaqueIdx, opqIdxStart, outMesh.opaqueMeta, 0u);
                    if (outMesh.cutoutIdx.size() > cutIdxStart) appendSliceMeta(outMesh.cutoutVerts, outMesh.cutoutIdx, cutIdxStart, outMesh.cutoutMeta, 1u);
                    if (outMesh.waterIdx.size()  > watIdxStart) appendSliceMeta(outMesh.waterVerts,  outMesh.waterIdx,  watIdxStart, outMesh.waterMeta,  2u);
                };
                if (c.voxelClass == 7u) {
                    if (c.shapeKind == 6u) {
                        // Exact Minecraft crossed 3-texel cutout chain planes along pillar_axis (0=Y, 1=X, 2=Z)
                        auto emitChainQuad = [&](const float p[4][3], float nx, float ny, float nz) {
                            const uint32_t base = static_cast<uint32_t>(outMesh.cutoutVerts.size());
                            const uint32_t pnf  = PackNormal24(nx, ny, nz, static_cast<uint8_t>(c.matIdSide & 0x3Fu));
                            for (int k = 0; k < 4; ++k) {
                                BridgeChunkVertex bv{};
                                bv.position[0] = static_cast<float>(x) + p[k][0];
                                bv.position[1] = static_cast<float>(y) + p[k][1];
                                bv.position[2] = static_cast<float>(z) + p[k][2];
                                bv.uv[0] = (k == 1 || k == 2) ? 0.996f : 0.004f;
                                bv.uv[1] = (k >= 2) ? 1.0f : 0.0f;
                                bv.packedNormalFlags = pnf;
                                outMesh.cutoutVerts.push_back(bv);
                            }
                            outMesh.cutoutIdx.push_back(base + 0u); outMesh.cutoutIdx.push_back(base + 1u); outMesh.cutoutIdx.push_back(base + 2u);
                            outMesh.cutoutIdx.push_back(base + 0u); outMesh.cutoutIdx.push_back(base + 2u); outMesh.cutoutIdx.push_back(base + 3u);
                            outMesh.cutoutIdx.push_back(base + 0u); outMesh.cutoutIdx.push_back(base + 3u); outMesh.cutoutIdx.push_back(base + 2u);
                            outMesh.cutoutIdx.push_back(base + 0u); outMesh.cutoutIdx.push_back(base + 2u); outMesh.cutoutIdx.push_back(base + 1u);
                        };
                        constexpr float kC0 = 0.40625f, kC1 = 0.59375f;
                        const uint8_t ax = c.shapeMeta & 3u;
                        if (ax == 1u) { // X axis
                            const float q1[4][3] = { {0,kC0,kC0}, {0,kC1,kC1}, {1,kC1,kC1}, {1,kC0,kC0} };
                            const float q2[4][3] = { {0,kC0,kC1}, {0,kC1,kC0}, {1,kC1,kC0}, {1,kC0,kC1} };
                            emitChainQuad(q1, 0.0f, 0.7071f, -0.7071f);
                            emitChainQuad(q2, 0.0f, 0.7071f,  0.7071f);
                        } else if (ax == 2u) { // Z axis
                            const float q1[4][3] = { {kC0,kC0,0}, {kC1,kC1,0}, {kC1,kC1,1}, {kC0,kC0,1} };
                            const float q2[4][3] = { {kC0,kC1,0}, {kC1,kC0,0}, {kC1,kC0,1}, {kC0,kC1,1} };
                            emitChainQuad(q1, 0.7071f, -0.7071f, 0.0f);
                            emitChainQuad(q2, 0.7071f,  0.7071f, 0.0f);
                        } else { // Y axis (vertical)
                            const float q1[4][3] = { {kC0,0,kC0}, {kC1,0,kC1}, {kC1,1,kC1}, {kC0,1,kC0} };
                            const float q2[4][3] = { {kC0,0,kC1}, {kC1,0,kC0}, {kC1,1,kC0}, {kC0,1,kC1} };
                            emitChainQuad(q1, 0.7071f, 0.0f, -0.7071f);
                            emitChainQuad(q2, 0.7071f, 0.0f,  0.7071f);
                        }
                    } else if (c.shapeKind == 5u) {
                        // Exact Mojang cutout iron_bars / copper_bars: 2/16-thick center post + connected cutout arms
                        // Emitted into cutoutVerts with Band 4 WIC mask so transparent gaps clip cleanly (zero black pixels)
                        // and DXR casts perforated bar shadows!
                        auto barConn = [&](int qx, int qy, int qz) noexcept {
                            const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                            return (ni.voxelClass == 1u) || (ni.voxelClass == 5u) ||
                                   (ni.voxelClass == 4u && (ni.shapeKind == 3u || ni.shapeKind == 4u)) ||
                                   (ni.voxelClass == 7u && (ni.shapeKind == 5u || ni.shapeKind == 3u));
                        };
                        const float bBase = (c.cutoutMaskId > 0u) ? (6144.0f + static_cast<float>(c.cutoutMaskId)) : 12.0f;
                        auto emitBarBox = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
                            const size_t s = outMesh.cutoutVerts.size();
                            EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, x0, y0, z0, x1, y1, z1, c.matIdTop, c.matIdSide, 0u);
                            for (size_t i = s; i < outMesh.cutoutVerts.size(); ++i) {
                                auto& vert = outMesh.cutoutVerts[i];
                                const int8_t nx = static_cast<int8_t>(vert.packedNormalFlags & 0xFFu);
                                const int8_t ny = static_cast<int8_t>((vert.packedNormalFlags >> 8u) & 0xFFu);
                                const float lx = std::clamp(vert.position[0] - static_cast<float>(x), 0.004f, 0.996f);
                                const float ly = std::clamp(vert.position[1] - static_cast<float>(y), 0.004f, 0.996f);
                                const float lz = std::clamp(vert.position[2] - static_cast<float>(z), 0.004f, 0.996f);
                                if (ny > 64 || ny < -64)       { vert.uv[0] = bBase + lx; vert.uv[1] = lz; }
                                else if (nx > 64 || nx < -64)  { vert.uv[0] = bBase + lz; vert.uv[1] = ly; }
                                else                           { vert.uv[0] = bBase + lx; vert.uv[1] = ly; }
                            }
                        };
                        const bool cPX = barConn(x + 1, y, z), cNX = barConn(x - 1, y, z);
                        const bool cPZ = barConn(x, y, z + 1), cNZ = barConn(x, y, z - 1);
                        emitBarBox(0.4375f, 0.0f, 0.4375f, 0.5625f, 1.0f, 0.5625f);
                        if (cPX) emitBarBox(0.5625f, 0.0f, 0.4375f, 1.0f,    1.0f, 0.5625f);
                        if (cNX) emitBarBox(0.0f,    0.0f, 0.4375f, 0.4375f, 1.0f, 0.5625f);
                        if (cPZ) emitBarBox(0.4375f, 0.0f, 0.5625f, 0.5625f, 1.0f, 1.0f);
                        if (cNZ) emitBarBox(0.4375f, 0.0f, 0.0f,    0.5625f, 1.0f, 0.4375f);
                    } else if (c.shapeKind == 30u) {
                        // Brewing stand: 3 thin 6x2x6 base pads + central 2x14x2 blaze rod + 2 crossed cutout bottle-holder planes
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0625f, 0.0f, 0.3125f, 0.4375f, 0.125f, 0.6875f, 8u, 8u, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.5625f, 0.0f, 0.0625f, 0.9375f, 0.125f, 0.4375f, 8u, 8u, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.5625f, 0.0f, 0.5625f, 0.9375f, 0.125f, 0.9375f, 8u, 8u, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.0f, 0.4375f, 0.5625f, 0.875f, 0.5625f, 17u, 17u, 0u);
                        // Band 4 structural cutout (6144 + id) so glossy floor reflections never skip brewing-stand bottle holders
                        const float bsBase = (c.cutoutMaskId > 0u) ? (6144.0f + static_cast<float>(c.cutoutMaskId)) : 12.0f;
                        EmitCrossQuadFlora(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.875f, c.matIdSide, bsBase);
                    } else if (c.shapeKind == 31u) {
                        // Glow lichen: 1/16-thick cutout panels on each active multi_face_direction_bits face (fallback down/floor)
                        const uint8_t mask = (c.shapeMeta != 0u) ? c.shapeMeta : 1u;
                        const float glBase = (c.cutoutMaskId > 0u) ? (6144.0f + static_cast<float>(c.cutoutMaskId)) : 12.0f;
                        auto emitLichenFace = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
                            const size_t s = outMesh.cutoutVerts.size();
                            EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, x0, y0, z0, x1, y1, z1, c.matIdTop, c.matIdSide, 0u);
                            for (size_t i = s; i < outMesh.cutoutVerts.size(); ++i) {
                                auto& vert = outMesh.cutoutVerts[i];
                                const int8_t nx = static_cast<int8_t>(vert.packedNormalFlags & 0xFFu);
                                const int8_t ny = static_cast<int8_t>((vert.packedNormalFlags >> 8u) & 0xFFu);
                                const float lx = std::clamp(vert.position[0] - static_cast<float>(x), 0.004f, 0.996f);
                                const float ly = std::clamp(vert.position[1] - static_cast<float>(y), 0.004f, 0.996f);
                                const float lz = std::clamp(vert.position[2] - static_cast<float>(z), 0.004f, 0.996f);
                                if (ny > 64 || ny < -64)       { vert.uv[0] = glBase + lx; vert.uv[1] = lz; }
                                else if (nx > 64 || nx < -64)  { vert.uv[0] = glBase + lz; vert.uv[1] = ly; }
                                else                           { vert.uv[0] = glBase + lx; vert.uv[1] = ly; }
                            }
                        };
                        if (mask & 1u)  emitLichenFace(0.0f, 0.0f,    0.0f, 1.0f, 0.0625f, 1.0f); // down (floor)
                        if (mask & 2u)  emitLichenFace(0.0f, 0.9375f, 0.0f, 1.0f, 1.0f,    1.0f); // up (ceiling)
                        if (mask & 4u)  emitLichenFace(0.0f, 0.0f, 0.0f,    1.0f, 1.0f, 0.0625f); // north (-Z)
                        if (mask & 8u)  emitLichenFace(0.0f, 0.0f, 0.9375f, 1.0f, 1.0f, 1.0f);    // south (+Z)
                        if (mask & 16u) emitLichenFace(0.0f,    0.0f, 0.0f, 0.0625f, 1.0f, 1.0f); // west (-X)
                        if (mask & 32u) emitLichenFace(0.9375f, 0.0f, 0.0f, 1.0f,    1.0f, 1.0f); // east (+X)
                    } else if (c.shapeKind == 3u) {
                        // w66c/w76: Full-cube copper grate (Band 4: 6144+id, fallback 12.0 lattice; isolated from doors/trapdoors!)
                        const float gBase = (c.cutoutMaskId > 0u) ? (6144.0f + static_cast<float>(c.cutoutMaskId)) : 12.0f;
                        const size_t s = outMesh.cutoutVerts.size();
                        EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                        for (size_t i = 0u; i < 24u && (s + i) < outMesh.cutoutVerts.size(); ++i) {
                            auto& vert = outMesh.cutoutVerts[s + i];
                            const float lx = std::clamp(vert.position[0] - static_cast<float>(x), 0.004f, 0.996f);
                            const float ly = std::clamp(vert.position[1] - static_cast<float>(y), 0.004f, 0.996f);
                            const float lz = std::clamp(vert.position[2] - static_cast<float>(z), 0.004f, 0.996f);
                            if (i < 8u)       { vert.uv[0] = gBase + lx; vert.uv[1] = lz; }
                            else if (i < 16u) { vert.uv[0] = gBase + lz; vert.uv[1] = ly; }
                            else              { vert.uv[0] = gBase + lx; vert.uv[1] = ly; }
                        }
                    } else {
                        const uint8_t panelMeta = (c.shapeKind == 21u) ? resolveDoorBoundsMeta(x, y, z, c.shapeMeta) : c.shapeMeta;
                        const float uBase = (c.cutoutMaskId > 0u)
                            ? (4096.0f + static_cast<float>(c.cutoutMaskId))
                            : 10.0f;
                        EmitOrientedTrapdoorCutout(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, panelMeta, c.matIdTop, c.matIdSide, uBase);
                    }
                    if (waterloggedGrid[x][y][z]) {
                        uint8_t wCull = 0u;
                        for (int d = 0; d < 6; ++d) {
                            const CachedBlockInfo nbI = sampleNeighborInfo(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]);
                            if (nbI.voxelClass != 0u) wCull |= static_cast<uint8_t>(1u << d);
                        }
                        if (wCull != 0x3Fu) {
                            EmitSubBox(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.004f, 0.004f, 0.004f, 0.996f, 0.875f, 0.996f, 2u, 2u, wCull);
                        }
                    }
                    tagBlockVerts();
                    continue;
                }
                if (c.voxelClass == 6u) {
                    const float uBase = (c.cutoutMaskId > 0u)
                        ? (100.0f + static_cast<float>(c.cutoutMaskId))
                        : 2.0f;
                    const float fHeight = (c.cutoutMaskId > 0u) ? 1.0f : ((c.shapeMeta != 0u) ? 0.95f : 0.65f);
                    const uint8_t fMat = (c.matIdSide != 0u) ? c.matIdSide : 1u;
                    EmitCrossQuadFlora(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, fHeight, fMat, uBase);
                    if (waterloggedGrid[x][y][z]) {
                        uint8_t wCull = 0u;
                        for (int d = 0; d < 6; ++d) {
                            const CachedBlockInfo nbI = sampleNeighborInfo(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]);
                            if (nbI.voxelClass != 0u) wCull |= static_cast<uint8_t>(1u << d);
                        }
                        if (wCull != 0x3Fu) {
                            EmitSubBox(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.004f, 0.004f, 0.004f, 0.996f, 0.875f, 0.996f, 2u, 2u, wCull);
                        }
                    }
                    tagBlockVerts();
                    continue;
                }
                if (c.voxelClass == 4u) {
                    uint8_t cullMask = 0u;
                    uint8_t wCull    = 0u;
                    for (int d = 0; d < 6; ++d) {
                        const uint8_t nb = sampleNeighborClass(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]);
                        if (nb == 1u) cullMask |= static_cast<uint8_t>(1u << d);
                        if (nb != 0u) wCull |= static_cast<uint8_t>(1u << d);
                    }
                    if (waterloggedGrid[x][y][z]) {
                        // Prevent Z-fighting on waterlogged stairs/slabs: cull faces flush-covered by solid slab/stair faces
                        // and inset exposed water side/bottom faces by 4mm so zero coplanar faces exist!
                        if (c.shapeKind == 2u) {
                            const bool topSlab = (c.shapeMeta & 1u) != 0u;
                            wCull |= static_cast<uint8_t>(topSlab ? (1u << 0) : (1u << 1));
                        } else if (c.shapeKind == 1u) {
                            const int  wdir     = static_cast<int>(c.shapeMeta & 3u);
                            const bool upsideDn = (c.shapeMeta & 4u) != 0u;
                            wCull |= static_cast<uint8_t>(upsideDn ? (1u << 0) : (1u << 1));
                            // Full-height stair back wall covers face d = (2 + wdir): 0->+X(2), 1->-X(3), 2->+Z(4), 3->-Z(5)
                            wCull |= static_cast<uint8_t>(1u << (2 + wdir));
                        }
                        if (wCull != 0x3Fu) {
                            EmitSubBox(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.004f, 0.004f, 0.004f, 0.996f, 0.875f, 0.996f, 2u, 2u, wCull);
                        }
                    }
                    if (c.shapeKind == 2u) {
                        const bool top = (c.shapeMeta & 1u) != 0u;
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z,
                            0.0f, top ? 0.5f : 0.0f, 0.0f, 1.0f, top ? 1.0f : 0.5f, 1.0f,
                            c.matIdTop, c.matIdSide, cullMask);
                    } else if (c.shapeKind == 1u) {
                        const int  wdir     = static_cast<int>(c.shapeMeta & 3u);
                        const bool upsideDn = (c.shapeMeta & 4u) != 0u;
                        const float by0 = upsideDn ? 0.5f : 0.0f;
                        const float by1 = upsideDn ? 1.0f : 0.5f;
                        const float sy0 = upsideDn ? 0.0f : 0.5f;
                        const float sy1 = upsideDn ? 0.5f : 1.0f;
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z,
                            0.0f, by0, 0.0f, 1.0f, by1, 1.0f, c.matIdTop, c.matIdSide, cullMask);

                        float sx0 = (wdir == 0) ? 0.5f : 0.0f;
                        float sx1 = (wdir == 1) ? 0.5f : 1.0f;
                        float sz0 = (wdir == 2) ? 0.5f : 0.0f;
                        float sz1 = (wdir == 3) ? 0.5f : 1.0f;

                        auto isMatchingStair = [&](int qx, int qy, int qz, int dir, bool ud) noexcept {
                            const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                            return (ni.voxelClass == 4u && ni.shapeKind == 1u &&
                                    static_cast<int>(ni.shapeMeta & 3u) == dir &&
                                    ((ni.shapeMeta & 4u) != 0u) == ud);
                        };
                        const int bdx = kStairBack[wdir][0], bdz = kStairBack[wdir][1];
                        const CachedBlockInfo backNb = sampleNeighborInfo(x + bdx, y, z + bdz);
                        bool didOuter = false;
                        if (backNb.voxelClass == 4u && backNb.shapeKind == 1u && (((backNb.shapeMeta & 4u) != 0u) == upsideDn)) {
                            const int nw = static_cast<int>(backNb.shapeMeta & 3u);
                            if ((nw >> 1) != (wdir >> 1)) {
                                const int sdx = -kStairBack[nw][0], sdz = -kStairBack[nw][1];
                                if (!isMatchingStair(x + sdx, y, z + sdz, wdir, upsideDn)) {
                                    if (nw == 0) sx0 = 0.5f;
                                    else if (nw == 1) sx1 = 0.5f;
                                    else if (nw == 2) sz0 = 0.5f;
                                    else sz1 = 0.5f;
                                    didOuter = true;
                                }
                            }
                        }
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z,
                            sx0, sy0, sz0, sx1, sy1, sz1, c.matIdTop, c.matIdSide, cullMask);

                        if (!didOuter) {
                            const CachedBlockInfo frontNb = sampleNeighborInfo(x - bdx, y, z - bdz);
                            if (frontNb.voxelClass == 4u && frontNb.shapeKind == 1u && (((frontNb.shapeMeta & 4u) != 0u) == upsideDn)) {
                                const int nw = static_cast<int>(frontNb.shapeMeta & 3u);
                                if ((nw >> 1) != (wdir >> 1)) {
                                    const int sdx = kStairBack[nw][0], sdz = kStairBack[nw][1];
                                    if (!isMatchingStair(x + sdx, y, z + sdz, wdir, upsideDn)) {
                                        float ix0 = (wdir == 0) ? 0.0f : ((wdir == 1) ? 0.5f : ((nw == 0) ? 0.5f : 0.0f));
                                        float ix1 = (wdir == 0) ? 0.5f : ((wdir == 1) ? 1.0f : ((nw == 1) ? 0.5f : 1.0f));
                                        float iz0 = (wdir == 2) ? 0.0f : ((wdir == 3) ? 0.5f : ((nw == 2) ? 0.5f : 0.0f));
                                        float iz1 = (wdir == 2) ? 0.5f : ((wdir == 3) ? 1.0f : ((nw == 3) ? 0.5f : 1.0f));
                                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z,
                                            ix0, sy0, iz0, ix1, sy1, iz1, c.matIdTop, c.matIdSide, cullMask);
                                    }
                                }
                            }
                        }
                    } else if (c.shapeKind == 3u) {
                        // w39d: Exact Stone Wall posts (0.26..0.74) + neighbor-connected arms (0.325..0.675)
                        auto wallConn = [&](int qx, int qy, int qz) noexcept {
                            const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                            return (ni.voxelClass == 1u) || (ni.voxelClass == 4u && (ni.shapeKind == 3u || ni.shapeKind == 4u || ni.shapeKind == 5u));
                        };
                        const bool cPX = wallConn(x + 1, y, z), cNX = wallConn(x - 1, y, z);
                        const bool cPZ = wallConn(x, y, z + 1), cNZ = wallConn(x, y, z - 1);
                        const bool straightX = (cPX && cNX && !cPZ && !cNZ);
                        const bool straightZ = (cPZ && cNZ && !cPX && !cNX);
                        const bool hasPost = ((c.shapeMeta & 1u) != 0u) || (!straightX && !straightZ);
                        if (!hasPost && straightX) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.325f, 1.0f, 0.865f, 0.675f, c.matIdTop, c.matIdSide, cullMask);
                        } else if (!hasPost && straightZ) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.325f, 0.0f, 0.0f, 0.675f, 0.865f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        } else {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.26f, 0.0f, 0.26f, 0.74f, 0.99f, 0.74f, c.matIdTop, c.matIdSide, cullMask);
                            if (cPX) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.74f, 0.0f, 0.325f, 1.0f, 0.865f, 0.675f, c.matIdTop, c.matIdSide, cullMask);
                            if (cNX) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.325f, 0.26f, 0.865f, 0.675f, c.matIdTop, c.matIdSide, cullMask);
                            if (cPZ) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.325f, 0.0f, 0.74f, 0.675f, 0.865f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                            if (cNZ) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.325f, 0.0f, 0.0f, 0.675f, 0.865f, 0.26f, c.matIdTop, c.matIdSide, cullMask);
                        }
                    } else if (c.shapeKind == 4u) {
                        // Wooden fence post + dual horizontal rails
                        auto fenConn = [&](int qx, int qy, int qz) noexcept {
                            const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                            return (ni.voxelClass == 1u) || (ni.voxelClass == 4u && (ni.shapeKind == 4u || ni.shapeKind == 3u));
                        };
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.375f, 0.0f, 0.375f, 0.625f, 1.0f, 0.625f, c.matIdTop, c.matIdSide, cullMask);
                        if (fenConn(x + 1, y, z)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.625f, 0.375f, 0.4375f, 1.0f, 0.5625f, 0.5625f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.625f, 0.750f, 0.4375f, 1.0f, 0.9375f, 0.5625f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (fenConn(x - 1, y, z)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.375f, 0.4375f, 0.375f, 0.5625f, 0.5625f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.750f, 0.4375f, 0.375f, 0.9375f, 0.5625f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (fenConn(x, y, z + 1)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.375f, 0.625f, 0.5625f, 0.5625f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.750f, 0.625f, 0.5625f, 0.9375f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (fenConn(x, y, z - 1)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.375f, 0.0f, 0.5625f, 0.5625f, 0.375f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.750f, 0.0f, 0.5625f, 0.9375f, 0.375f, c.matIdTop, c.matIdSide, cullMask);
                        }
                    } else if (c.shapeKind == 5u) {
                        // Open iron/copper bars (slender posts + thin rails matching StandaloneEntry.cpp)
                        auto barConn = [&](int qx, int qy, int qz) noexcept {
                            const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                            return (ni.voxelClass == 1u) || (ni.voxelClass == 4u && (ni.shapeKind == 5u || ni.shapeKind == 3u));
                        };
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.0f, 0.453125f, 0.546875f, 1.0f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                        if (barConn(x + 1, y, z)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.78125f, 0.0f, 0.453125f, 0.875f, 1.0f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.546875f, 0.0f, 0.453125f, 1.0f, 0.09375f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.546875f, 0.90625f, 0.453125f, 1.0f, 1.0f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (barConn(x - 1, y, z)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.0f, 0.453125f, 0.21875f, 1.0f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.453125f, 0.453125f, 0.09375f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.90625f, 0.453125f, 0.453125f, 1.0f, 0.546875f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (barConn(x, y, z + 1)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.0f, 0.78125f, 0.546875f, 1.0f, 0.875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.0f, 0.546875f, 0.546875f, 0.09375f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.90625f, 0.546875f, 0.546875f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        }
                        if (barConn(x, y, z - 1)) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.0f, 0.125f, 0.546875f, 1.0f, 0.21875f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.0f, 0.0f, 0.546875f, 0.09375f, 0.453125f, c.matIdTop, c.matIdSide, cullMask);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.453125f, 0.90625f, 0.0f, 0.546875f, 1.0f, 0.453125f, c.matIdTop, c.matIdSide, cullMask);
                        }
                    } else if (c.shapeKind == 6u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.40625f, 0.0f, 0.40625f, 0.59375f, 1.0f, 0.59375f, c.matIdTop, c.matIdSide, cullMask);
                    } else if (c.shapeKind == 7u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 0.125f, 1.0f, 0.125f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.0f, 0.0f, 1.0f, 1.0f, 0.125f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.875f, 0.125f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.0f, 0.875f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.0f, 0.0f, 0.875f, 0.125f, 0.125f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.875f, 0.0f, 0.875f, 1.0f, 0.125f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.0f, 0.875f, 0.875f, 0.125f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.875f, 0.875f, 0.875f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.125f, 0.125f, 0.125f, 0.875f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.875f, 0.125f, 0.125f, 1.0f, 0.875f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.0f, 0.125f, 1.0f, 0.125f, 0.875f, c.matIdTop, c.matIdSide, cullMask);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.875f, 0.125f, 1.0f, 1.0f, 0.875f, c.matIdTop, c.matIdSide, cullMask);
                    } else if (c.shapeKind == 8u) {
                    // Wooden torch stick BLAS shadow proxy strictly below flame origin (floor oy=0.62, wall oy=0.76)
                    // so flames never self-shadow the supporting wall or their own head.
                    if (c.shapeMeta == 0u)      EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.0f,    0.4375f, 0.5625f, 0.50f,   0.5625f, c.matIdTop, c.matIdSide, 0u);
                    else if (c.shapeMeta == 1u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.84f,   0.1875f, 0.4375f, 0.96f,   0.58f,   0.5625f, c.matIdTop, c.matIdSide, 0u);
                    else if (c.shapeMeta == 2u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.04f,   0.1875f, 0.4375f, 0.16f,   0.58f,   0.5625f, c.matIdTop, c.matIdSide, 0u);
                    else if (c.shapeMeta == 3u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.1875f, 0.84f,   0.5625f, 0.58f,   0.96f,   c.matIdTop, c.matIdSide, 0u);
                    else if (c.shapeMeta == 4u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.1875f, 0.04f,   0.5625f, 0.58f,   0.16f,   c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 9u) {
                    // Exact Minecraft 6x7x6 lantern body + 4x2x4 top cap (matches lantern.png UV layout 1:1, includes full glowing glass body!)
                    const float yOff = (c.shapeMeta != 0u) ? 0.0625f : 0.0f;
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.3125f, yOff + 0.0f,    0.3125f, 0.6875f, yOff + 0.4375f, 0.6875f, c.matIdTop, c.matIdSide, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.375f,  yOff + 0.4375f, 0.375f,  0.625f,  yOff + 0.5625f, 0.625f,  c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 10u) {
                    // w64: Slim 3-texel centered bamboo stalk
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.40625f, 0.0f, 0.40625f, 0.59375f, 1.0f, 0.59375f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 11u || c.shapeKind == 21u) {
                    // w64/w65/w68: Solid oriented 3/16-thick trapdoor or synced door panel
                    const uint8_t panelMeta = (c.shapeKind == 21u) ? resolveDoorBoundsMeta(x, y, z, c.shapeMeta) : c.shapeMeta;
                    float x0, y0, z0, x1, y1, z1;
                    GetTrapdoorBounds(panelMeta, x0, y0, z0, x1, y1, z1);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, x0, y0, z0, x1, y1, z1, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 12u) {
                    // w65: Oriented 5/16-deep wall-mounted shelf (0=north->z[0.6875..1], 1=south->z[0..0.3125], 2=west->x[0.6875..1], 3=east->x[0..0.3125])
                    const uint8_t cd = c.shapeMeta & 3u;
                    if (cd == 0u)      EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.6875f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    else if (cd == 1u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.3125f, c.matIdTop, c.matIdSide, 0u);
                    else if (cd == 2u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.6875f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    else               EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 0.3125f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 13u) {
                    // w65/w82: Fence gate (posts + rails + center stile with twin open window gaps when closed; side posts when open)
                    const bool open = (c.shapeMeta & 4u) != 0u;
                    const bool zAxis = ((c.shapeMeta & 1u) != 0u);
                    if (!open) {
                        if (zAxis) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.3125f, 0.0f,    0.5625f, 1.0f,    0.125f,  c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.3125f, 0.875f,  0.5625f, 1.0f,    1.0f,    c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.375f,  0.375f,  0.5625f, 0.9375f, 0.625f,  c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.375f,  0.125f,  0.5625f, 0.5625f, 0.875f,  c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.750f,  0.125f,  0.5625f, 0.9375f, 0.875f,  c.matIdTop, c.matIdSide, 0u);
                        } else {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.3125f, 0.4375f, 0.125f,  1.0f,    0.5625f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f,  0.3125f, 0.4375f, 1.0f,    1.0f,    0.5625f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.375f,  0.375f,  0.4375f, 0.625f,  0.9375f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f,  0.375f,  0.4375f, 0.875f,  0.5625f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f,  0.750f,  0.4375f, 0.875f,  0.9375f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                        }
                    } else {
                        if (zAxis) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.3125f, 0.0f,    0.5625f, 1.0f, 0.125f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.3125f, 0.875f,  0.5625f, 1.0f, 1.0f,   c.matIdTop, c.matIdSide, 0u);
                        } else {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.3125f, 0.4375f, 0.125f,  1.0f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f,  0.3125f, 0.4375f, 1.0f,    1.0f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                        }
                    }
                } else if (c.shapeKind == 14u) {
                    // w65: Scaffolding top deck + 4 corner posts
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.875f, 0.0f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 0.125f, 0.875f, 0.125f, c.matIdTop, c.matIdSide, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.0f, 0.0f, 1.0f, 0.875f, 0.125f, c.matIdTop, c.matIdSide, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.875f, 0.125f, 0.875f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.0f, 0.875f, 1.0f, 0.875f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 15u) {
                    // w66: Expand chests slightly (+0.004m) and connect adjacent double-chests seamlessly (never merge ender_chest!)
                    auto isAdjChest = [&](int qx, int qy, int qz) noexcept {
                        if (c.shapeMeta != 0u) return false;
                        const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                        return ni.voxelClass == 4u && ni.shapeKind == 15u && ni.shapeMeta == 0u;
                    };
                    // Keep static chest proxy well inset inside Mojang's exact 0.0625..0.9375, 0..0.875 chest mesh
                    // so unified Simple Actor G-buffer faces & lids never self-shadow against RAY_MASK_OPAQUE!
                    const float x0 = isAdjChest(x - 1, y, z) ? 0.0f : 0.10f;
                    const float x1 = isAdjChest(x + 1, y, z) ? 1.0f : 0.90f;
                    const float z0 = isAdjChest(x, y, z - 1) ? 0.0f : 0.10f;
                    const float z1 = isAdjChest(x, y, z + 1) ? 1.0f : 0.90f;
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, x0, 0.02f, z0, x1, 0.80f, z1, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 22u) {
                    // Standalone decorated_pot (14x16x14 px body, never merges with adjacent pots or chests)
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0625f, 0.0f, 0.0625f, 0.9375f, 1.0f, 0.9375f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 16u) {
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, 0.5625f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 17u) {
                    // Exact Minecraft 4 crossed wooden campfire logs + ash bed (extinguished = clean wood deck; lit = logs + crossed flame!)
                    const bool extinguished = (c.shapeMeta & 1u) != 0u;
                    const bool isSoul       = (c.shapeMeta & 2u) != 0u;
                    const bool rotZ         = (((c.shapeMeta >> 2u) & 2u) != 0u);
                    if (!rotZ) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.0f,    0.0625f, 1.0f,    0.25f,   0.3125f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.0f,    0.6875f, 1.0f,    0.25f,   0.9375f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0625f, 0.1875f, 0.0f,    0.3125f, 0.4375f, 1.0f,    c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.6875f, 0.1875f, 0.0f,    0.9375f, 0.4375f, 1.0f,    c.matIdTop, c.matIdSide, 0u);
                    } else {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0625f, 0.0f,    0.0f,    0.3125f, 0.25f,   1.0f,    c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.6875f, 0.0f,    0.0f,    0.9375f, 0.25f,   1.0f,    c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.1875f, 0.0625f, 1.0f,    0.4375f, 0.3125f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,    0.1875f, 0.6875f, 1.0f,    0.4375f, 0.9375f, c.matIdTop, c.matIdSide, 0u);
                    }
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.3125f, 0.0f, 0.3125f, 0.6875f, 0.0625f, 0.6875f, c.matIdTop, c.matIdSide, 0u);
                    if (!extinguished) {
                        const size_t fireIdxStart = outMesh.cutoutIdx.size();
                        EmitCrossQuadFlora(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.95f, isSoul ? 18u : 17u, 2.0f);
                        uint16_t fireTileId = 0u;
                        if (const BedrockHostApiV3* hv3 = QueryHostApiV3Streamer(); hv3 != nullptr && hv3->QueryBlockTileIdsByNameV3 != nullptr) {
                            BedrockHostBlockTileV3 ft{};
                            if (hv3->QueryBlockTileIdsByNameV3(isSoul ? "soul_campfire_fire" : "campfire_fire", &ft) != 0) {
                                fireTileId = ft.topTileId ? ft.topTileId : ft.sideTileId;
                            }
                        }
                        for (size_t qi = fireIdxStart; qi + 5u < outMesh.cutoutIdx.size(); qi += 6u) {
                            BridgeSimpleQuadMeta fm{};
                            fm.tileId    = fireTileId;
                            fm.tileFlags = (1u << 2) | (1u << 5); // cutout + crossQuad
                            fm.ipbrClass = isSoul ? 58u : 57u;
                            fm.tintRgb24 = 0xFFFFFFu;
                            outMesh.cutoutMeta.push_back(fm);
                        }
                        // Tag opaque logs now without re-tagging the flame cutout quads
                        if (outMesh.opaqueVerts.size() > opqStart) TagVertsPackRgb(outMesh.opaqueVerts, opqStart, packTopPref, packSidePref);
                        if (outMesh.opaqueIdx.size() > opqIdxStart) appendSliceMeta(outMesh.opaqueVerts, outMesh.opaqueIdx, opqIdxStart, outMesh.opaqueMeta, 0u);
                        if (outMesh.waterIdx.size()  > watIdxStart) appendSliceMeta(outMesh.waterVerts,  outMesh.waterIdx,  watIdxStart, outMesh.waterMeta,  2u);
                        continue;
                    }
                } else if (c.shapeKind == 18u) {
                    const float h = std::min(1.0f, static_cast<float>(c.shapeMeta + 1u) * 0.125f);
                    if (h <= 0.126f) {
                        // Procedural thin sheet (1-layer snow <= 2/16m): emit into cutoutVerts with Band 5 (8192.0f) for physical light transmission
                        EmitSubBoxUv(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, h, 1.0f, c.matIdTop, c.matIdSide, 0u, 8192.0f);
                    } else {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, h, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    }
                } else if (c.shapeKind == 19u) {
                    const float h = (c.shapeMeta == 4u) ? 0.0625f : ((c.shapeMeta == 3u) ? 0.9375f : ((c.shapeMeta == 1u) ? 0.375f : ((c.shapeMeta == 2u) ? 0.75f : 0.50f)));
                    if (h <= 0.126f) {
                        // Procedural thin sheet (carpets, moss carpets <= 2/16m): emit into cutoutVerts with Band 5 (8192.0f) for physical light transmission
                        EmitSubBoxUv(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, h, 1.0f, c.matIdTop, c.matIdSide, 0u, 8192.0f);
                    } else {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, h, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    }
                } else if (c.shapeKind == 20u) {
                    if (c.shapeMeta == 1u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.625f, 0.0f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.25f, 0.25f, 0.25f, 0.75f, 0.625f, 0.75f, c.matIdTop, c.matIdSide, 0u);
                    } else if (c.shapeMeta == 2u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, 0.25f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.25f, 0.0f, 1.0f, 1.0f, 0.125f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.25f, 0.875f, 1.0f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.25f, 0.125f, 0.125f, 1.0f, 0.875f, c.matIdTop, c.matIdSide, 0u);
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.875f, 0.25f, 0.125f, 1.0f, 1.0f, 0.875f, c.matIdTop, c.matIdSide, 0u);
                    } else if (c.shapeMeta == 3u) {
                        // Exact Minecraft 6x6x6 flower_pot ([5..11]/16 XZ, [0..6]/16 Y) matching flower_pot.png UV layout 1:1
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.3125f, 0.0f, 0.3125f, 0.6875f, 0.375f, 0.6875f, c.matIdTop, c.matIdSide, 0u);
                    } else {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.1875f, 0.0f, 0.1875f, 0.8125f, 0.75f, 0.8125f, c.matIdTop, c.matIdSide, 0u);
                    }
                } else if (c.shapeKind == 23u || c.shapeKind == 24u) {
                    // Exact 6-way Minecraft lightning_rod (2x12 shaft + 4x4 bulb) & end_rod (4x1 base + 2x15 glowing shaft)
                    auto emitOrientedBox = [&](float u0, float v0, float w0, float u1, float v1, float w1) {
                        // Local (u, v=along-axis 0..1, w) -> world-oriented block box for facing_direction 0..5
                        switch (c.shapeMeta & 7u) {
                        case 0u: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, u0, 1.0f - v1, w0, u1, 1.0f - v0, w1, c.matIdTop, c.matIdSide, 0u); break; // down (-Y)
                        case 2u: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, u0, w0, 1.0f - v1, u1, w1, 1.0f - v0, c.matIdTop, c.matIdSide, 0u); break; // north (-Z)
                        case 3u: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, u0, w0, v0,        u1, w1, v1,        c.matIdTop, c.matIdSide, 0u); break; // south (+Z)
                        case 4u: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 1.0f - v1, u0, w0, 1.0f - v0, u1, w1, c.matIdTop, c.matIdSide, 0u); break; // west (-X)
                        case 5u: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, v0,        u0, w0, v1,        u1, w1, c.matIdTop, c.matIdSide, 0u); break; // east (+X)
                        default: EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, u0, v0,        w0, u1, v1,        w1, c.matIdTop, c.matIdSide, 0u); break; // up (+Y)
                        }
                    };
                    if (c.shapeKind == 23u) {
                        emitOrientedBox(0.4375f, 0.0f,   0.4375f, 0.5625f, 0.75f, 0.5625f); // 2x12x2 shaft
                        emitOrientedBox(0.375f,  0.75f,  0.375f,  0.625f,  1.0f,  0.625f);  // 4x4x4 head bulb
                    } else {
                        emitOrientedBox(0.375f,  0.0f,    0.375f,  0.625f,  0.0625f, 0.625f);  // 4x1x4 purpur base (first 36 indices)
                        emitOrientedBox(0.4375f, 0.0625f, 0.4375f, 0.5625f, 1.0f,    0.5625f); // 2x15x2 white glowing rod
                    }
                } else if (c.shapeKind == 25u) {
                    // Lever: 6x3x8 stone base (first 36 indices) + 2x10x2 stick
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.3125f, 0.0f, 0.25f, 0.6875f, 0.1875f, 0.75f, 8u, 8u, 0u);
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.125f, 0.4375f, 0.5625f, 0.6875f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 26u) {
                    // 1..4 Candles (2x6x2 px each)
                    const uint8_t cnt = static_cast<uint8_t>((c.shapeMeta & 3u) + 1u);
                    if (cnt == 1u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.4375f, 0.0f, 0.4375f, 0.5625f, 0.375f, 0.5625f, c.matIdTop, c.matIdSide, 0u);
                    } else {
                        static constexpr float kCandlePos[4][3] = {
                            { 0.3125f, 0.3125f, 0.375f }, { 0.5625f, 0.375f,  0.3125f },
                            { 0.375f,  0.5625f, 0.25f  }, { 0.5625f, 0.5625f, 0.375f  }
                        };
                        for (uint8_t ci = 0u; ci < cnt; ++ci) {
                            EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z,
                                kCandlePos[ci][0], 0.0f, kCandlePos[ci][1],
                                kCandlePos[ci][0] + 0.125f, kCandlePos[ci][2], kCandlePos[ci][1] + 0.125f,
                                c.matIdTop, c.matIdSide, 0u);
                        }
                    }
                } else if (c.shapeKind == 27u) {
                    // Sea pickle (4x6x4 px)
                    EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.375f, 0.0f, 0.375f, 0.625f, 0.375f, 0.625f, c.matIdTop, c.matIdSide, 0u);
                } else if (c.shapeKind == 32u) {
                    // Nether portal 4/16-thick glowing panel oriented along portal_axis (0=X, 1=Z)
                    if ((c.shapeMeta & 1u) != 0u) {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.375f, 0.0f, 0.0f, 0.625f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    } else {
                        EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f, 0.0f, 0.375f, 1.0f, 1.0f, 0.625f, c.matIdTop, c.matIdSide, 0u);
                    }
                } else if (c.shapeKind == 29u) {
                    // Exact 6-way 12x12x1 px item_frame / glow_item_frame mounted flush against supporting wall
                    const uint8_t fd = c.shapeMeta & 7u;
                    if (fd == 0u)      EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.9375f, 0.125f, 0.875f, 1.0f,    0.875f, c.matIdTop, c.matIdSide, 0u); // down (-Y, on ceiling)
                    else if (fd == 1u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.0f,    0.125f, 0.875f, 0.0625f, 0.875f, c.matIdTop, c.matIdSide, 0u); // up (+Y, on floor)
                    else if (fd == 3u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.125f,  0.0f,   0.875f, 0.875f,  0.0625f, c.matIdTop, c.matIdSide, 0u); // south (+Z)
                    else if (fd == 4u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.9375f,0.125f,  0.125f, 1.0f,   0.875f,  0.875f, c.matIdTop, c.matIdSide, 0u); // west (-X)
                    else if (fd == 5u) EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.0f,   0.125f,  0.125f, 0.0625f,0.875f,  0.875f, c.matIdTop, c.matIdSide, 0u); // east (+X)
                    else               EmitSubBox(outMesh.opaqueVerts, outMesh.opaqueIdx, x, y, z, 0.125f, 0.125f,  0.9375f,0.875f, 0.875f,  1.0f,   c.matIdTop, c.matIdSide, 0u); // north (-Z)
                } else if (c.shapeKind == 28u) {
                    // Wall-mounted cutout ladder panel (1/16 thick against supporting wall)
                    const size_t ladIdxStart = outMesh.cutoutIdx.size();
                    const uint8_t ld = c.shapeMeta & 7u;
                    if (ld == 3u)      EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.0f,    1.0f, 1.0f, 0.0625f, c.matIdTop, c.matIdSide, 0u);
                    else if (ld == 4u) EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.9375f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f,    c.matIdTop, c.matIdSide, 0u);
                    else if (ld == 5u) EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.0f,    0.0625f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, 0u);
                    else               EmitSubBox(outMesh.cutoutVerts, outMesh.cutoutIdx, x, y, z, 0.0f, 0.0f, 0.9375f, 1.0f, 1.0f, 1.0f,    c.matIdTop, c.matIdSide, 0u);
                    if (outMesh.cutoutIdx.size() > ladIdxStart) {
                        appendSliceMeta(outMesh.cutoutVerts, outMesh.cutoutIdx, ladIdxStart, outMesh.cutoutMeta, 1u);
                    }
                    continue;
                }
                    tagBlockVerts();
                    continue;
                }
                if (c.voxelClass == 5u) {
                    // Connect glass panes only to solid blocks, glass blocks, partial solids, or other panes (never air/water/flora!)
                    auto pConn = [&](int qx, int qy, int qz) noexcept {
                        const CachedBlockInfo ni = sampleNeighborInfo(qx, qy, qz);
                        return (ni.voxelClass == 1u) || (ni.voxelClass == 4u) || (ni.voxelClass == 5u) ||
                               (ni.voxelClass == 3u && ni.transTintId > 0u);
                    };
                    uint8_t pCull = 0u;
                    uint8_t wCull = 0u;
                    for (int d = 0; d < 6; ++d) {
                        const CachedBlockInfo ni = sampleNeighborInfo(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]);
                        if (ni.voxelClass == 1u || (ni.voxelClass == 5u && ni.transTintId == c.transTintId)) pCull |= static_cast<uint8_t>(1u << d);
                        if (ni.voxelClass != 0u) wCull |= static_cast<uint8_t>(1u << d);
                    }
                    if (waterloggedGrid[x][y][z] && wCull != 0x3Fu) {
                        EmitSubBox(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.004f, 0.004f, 0.004f, 0.996f, 0.875f, 0.996f, 2u, 2u, wCull);
                    }
                    const bool cPX = pConn(x + 1, y, z), cNX = pConn(x - 1, y, z);
                    const bool cPZ = pConn(x, y, z + 1), cNZ = pConn(x, y, z - 1);
                    const float uT = -static_cast<float>(c.transTintId);
                    // Emit merged seamless pane slabs with zero redundant internal faces!
                    const float x0 = cNX ? 0.0f : 0.4375f;
                    const float x1 = cPX ? 1.0f : 0.5625f;
                    const float z0 = cNZ ? 0.0f : 0.4375f;
                    const float z1 = cPZ ? 1.0f : 0.5625f;
                    if (!cPZ && !cNZ) {
                        // Pure X-axis window (or isolated center post): single seamless slab
                        EmitSubBoxUv(outMesh.waterVerts, outMesh.waterIdx, x, y, z, x0, 0.0f, 0.4375f, x1, 1.0f, 0.5625f, c.matIdTop, c.matIdSide, pCull, uT);
                    } else if (!cPX && !cNX) {
                        // Pure Z-axis window: single seamless slab
                        EmitSubBoxUv(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.4375f, 0.0f, z0, 0.5625f, 1.0f, z1, c.matIdTop, c.matIdSide, pCull, uT);
                    } else {
                        // Corner / T-junction / Cross-junction: merged X bar + non-overlapping Z arms (zero coplanar faces!)
                        EmitSubBoxUv(outMesh.waterVerts, outMesh.waterIdx, x, y, z, x0, 0.0f, 0.4375f, x1, 1.0f, 0.5625f, c.matIdTop, c.matIdSide, pCull, uT);
                        if (cPZ) EmitSubBoxUv(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.4375f, 0.0f, 0.5625f, 0.5625f, 1.0f, 1.0f, c.matIdTop, c.matIdSide, static_cast<uint8_t>(pCull | (1u << 5)), uT);
                        if (cNZ) EmitSubBoxUv(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.4375f, 0.0f, 0.0f, 0.5625f, 1.0f, 0.4375f, c.matIdTop, c.matIdSide, static_cast<uint8_t>(pCull | (1u << 4)), uT);
                    }
                    tagBlockVerts();
                    continue;
                }
                if (c.voxelClass == 3u && c.transTintId == 0u) {
                    // Exact Minecraft water levels (0=source 14/16, 1..7=flowing slope, 8..15=falling full cube)
                    auto waterHeightOf = [&](const CachedBlockInfo& wi, int qx, int qy, int qz) noexcept -> float {
                        const uint8_t ld = wi.shapeMeta & 15u;
                        const CachedBlockInfo upI = sampleNeighborInfo(qx, qy + 1, qz);
                        if (ld >= 8u || (upI.voxelClass == 3u && upI.transTintId == 0u)) return 1.0f;
                        if (ld == 0u) return 0.875f;
                        return std::max(0.125f, static_cast<float>(8u - ld) * (0.875f / 8.0f));
                    };
                    const float topH = waterHeightOf(c, x, y, z);
                    uint8_t wCull = 0u;
                    for (int d = 0; d < 6; ++d) {
                        const int nx = x + kDirs[d][0], ny = y + kDirs[d][1], nz = z + kDirs[d][2];
                        const CachedBlockInfo nbI = sampleNeighborInfo(nx, ny, nz);
                        if (nbI.voxelClass == 1u) {
                            wCull |= static_cast<uint8_t>(1u << d);
                        } else if (nbI.voxelClass == 3u && nbI.transTintId == 0u) {
                            if (d == 0 || d == 1 || waterHeightOf(nbI, nx, ny, nz) >= topH - 0.01f) {
                                wCull |= static_cast<uint8_t>(1u << d);
                            }
                        }
                    }
                    if (wCull != 0x3Fu) {
                        EmitSubBox(outMesh.waterVerts, outMesh.waterIdx, x, y, z, 0.0f, 0.0f, 0.0f, 1.0f, topH, 1.0f, 2u, 2u, wCull);
                    }
                    tagBlockVerts();
                    continue;
                }
                auto& verts   = (c.voxelClass == 1u) ? outMesh.opaqueVerts : ((c.voxelClass == 2u) ? outMesh.cutoutVerts : outMesh.waterVerts);
                auto& indices = (c.voxelClass == 1u) ? outMesh.opaqueIdx   : ((c.voxelClass == 2u) ? outMesh.cutoutIdx   : outMesh.waterIdx);
                for (int d = 0; d < 6; ++d) {
                    const CachedBlockInfo nbI = sampleNeighborInfo(x + kDirs[d][0], y + kDirs[d][1], z + kDirs[d][2]);
                    const uint8_t nb = nbI.voxelClass;
                    bool emit = false;
                    if (c.voxelClass == 1u)      emit = (nb != 1u);
                    else if (c.voxelClass == 2u) emit = (nb == 0u || nb == 3u || nb == 4u || nb == 5u || nb == 6u || nb == 7u);
                    else if (c.transTintId > 0u) emit = (nb != 1u && !(nb == 3u && nbI.transTintId == c.transTintId));
                    else                         emit = (nb != 1u && !(nb == 3u && nbI.transTintId == 0u));
                    if (emit) {
                        const uint8_t faceMatId = static_cast<uint8_t>(((d == 0) ? c.matIdTop : c.matIdSide) & 0x3Fu);
                        if (c.voxelClass == 3u && c.transTintId > 0u) EmitCubeFaceUv(verts, indices, x, y, z, d, faceMatId, -static_cast<float>(c.transTintId));
                        else EmitCubeFace(verts, indices, x, y, z, d, faceMatId, c.voxelClass == 1u);
                    }
                    if (waterloggedGrid[x][y][z] && nb == 0u) EmitCubeFace(outMesh.waterVerts, outMesh.waterIdx, x, y, z, d, 2u);
                }
                tagBlockVerts();
            }
        }
    }
    if ((outMesh.waterIdx.size() % 3u) != 0u) {
        outMesh.waterIdx.clear();
        outMesh.waterVerts.clear();
        outMesh.waterMeta.clear();
    } else {
        const size_t wVertCount = outMesh.waterVerts.size();
        for (uint32_t idx : outMesh.waterIdx) {
            if (idx >= wVertCount) {
                outMesh.waterIdx.clear();
                outMesh.waterVerts.clear();
                outMesh.waterMeta.clear();
                break;
            }
        }
    }
    return true;
}

void MeshWorkerLoop() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    for (;;) {
        PendingMeshJob job{};
        {
            std::unique_lock<std::mutex> lk(g_MeshJobMutex);
            g_MeshJobCv.wait(lk, [] { return g_MeshWorkerStop || !g_MeshJobs.empty(); });
            if (g_MeshWorkerStop) break;
            job = std::move(g_MeshJobs.front());
            g_MeshJobs.pop_front();
        }
        if (job.worldEpoch != g_MeshWorkerEpoch.load(std::memory_order_acquire)) continue;
        RuntimeBridge* bridge = g_MeshWorkerBridge.load(std::memory_order_acquire);
        if (bridge == nullptr) continue;

        VibrantPtBeginSehProbe();
        BridgeSubchunkMesh mesh{};
        const bool ok = BuildSubchunkMeshFromChunks(
            job.lcC, job.lcPX, job.lcNX, job.lcPZ, job.lcNZ,
            job.key, g_Structs, mesh
        );
        VibrantPtEndSehProbe();

        if (job.worldEpoch != g_MeshWorkerEpoch.load(std::memory_order_acquire)) continue;
        if (ok) {
            mesh.fromBlockEdit = job.isBlockEdit;
            const bool hasData = !mesh.opaqueVerts.empty() || !mesh.cutoutVerts.empty() ||
                                 !mesh.waterVerts.empty() || !mesh.emissiveLights.empty();
            {
                std::lock_guard<std::mutex> lk(g_QueueMutex);
                if (hasData) {
                    g_BuiltSet.insert(job.key);
                    g_EmptyBuildCounts.erase(job.key);
                    g_EmptyRetryFrame.erase(job.key);
                } else {
                    const bool nearCam = (std::abs(job.key.cx - job.camCx) <= 2 && std::abs(job.key.cz - job.camCz) <= 2);
                    if (nearCam && g_TicksSinceWorldReset <= 120u && g_NearResetRetriedSet.insert(job.key).second) {
                        g_NearResetRetryQueue.push_back(NearResetRetryItem{ job.key, g_TicksSinceWorldReset + 15u });
                    } else {
                        uint8_t& cnt = g_EmptyBuildCounts[job.key];
                        if (cnt < 250u) ++cnt;
                        if (cnt >= 4u) g_SettledEmptySet.insert(job.key);
                        const uint32_t jitter = (static_cast<uint32_t>(job.key.cx * 73856093 ^ job.key.cy * 19349663 ^ job.key.cz * 83492791)) & 63u;
                        g_EmptyRetryFrame[job.key] = g_EmptyRetryTick + std::min<uint32_t>(600u, 30u << std::min<uint8_t>(cnt, 4u)) + jitter;
                    }
                }
            }
            if (hasData) {
                if (g_MeshWorkerLoggedFirst != nullptr &&
                    !g_MeshWorkerLoggedFirst->load(std::memory_order_relaxed) &&
                    !g_MeshWorkerLoggedFirst->exchange(true, std::memory_order_acq_rel) && g_LogFn != nullptr) {
                    char buf[224]{};
                    std::snprintf(
                        buf, sizeof(buf),
                        "[STANDALONE_CHUNKS] First subchunk streamed (off-thread)! (%d,%d,%d) opqV=%zu cutV=%zu watV=%zu emit=%zu",
                        mesh.cx, mesh.cy, mesh.cz,
                        mesh.opaqueVerts.size(), mesh.cutoutVerts.size(),
                        mesh.waterVerts.size(), mesh.emissiveLights.size()
                    );
                    g_LogFn(buf);
                }
                bridge->SubmitSubchunkMesh(std::move(mesh));
                if (g_MeshWorkerStreamedCount != nullptr) {
                    g_MeshWorkerStreamedCount->fetch_add(1u, std::memory_order_relaxed);
                }
                EnqueueLiveLodChunk(job.key.cx, job.key.cz, job.isBlockEdit, job.key.cy);
            } else if (job.isBlockEdit) {
                bridge->RemoveSubchunk(job.key.cx, job.key.cy, job.key.cz, true);
            }
        } else {
            g_LastBuildErr.store(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(g_QueueMutex);
            uint8_t& cnt = g_EmptyBuildCounts[job.key];
            if (cnt < 250u) ++cnt;
            const uint32_t jitter = (static_cast<uint32_t>(job.key.cx * 73856093 ^ job.key.cy * 19349663 ^ job.key.cz * 83492791)) & 63u;
            g_EmptyRetryFrame[job.key] = g_EmptyRetryTick + std::min<uint32_t>(600u, 30u << std::min<uint8_t>(cnt, 4u)) + jitter;
        }
    }
}

void StartMeshWorker(RuntimeBridge* bridge, std::atomic<uint32_t>* streamedCnt, std::atomic<bool>* loggedFirst) noexcept {
    std::lock_guard<std::mutex> lk(g_MeshJobMutex);
    g_MeshWorkerBridge.store(bridge, std::memory_order_release);
    g_MeshWorkerStreamedCount = streamedCnt;
    g_MeshWorkerLoggedFirst   = loggedFirst;
    if (!g_MeshWorkerRunning) {
        g_MeshWorkerStop    = false;
        g_MeshWorkerRunning = true;
        g_MeshWorker = std::thread(&MeshWorkerLoop);
    }
}

void StopMeshWorker() noexcept {
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static RtlDllShutdownInProgressFn sShutFn = []() noexcept -> RtlDllShutdownInProgressFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
    }();
    const bool terminating = (sShutFn != nullptr && sShutFn() != 0);
    {
        std::lock_guard<std::mutex> lk(g_MeshJobMutex);
        g_MeshWorkerStop = true;
        g_MeshJobs.clear();
        g_MeshWorkerBridge.store(nullptr, std::memory_order_release);
    }
    g_MeshJobCv.notify_all();
    if (g_MeshWorker.joinable()) {
        if (terminating) g_MeshWorker.detach();
        else g_MeshWorker.join();
    }
    g_MeshWorkerRunning = false;
}

} // namespace

StandaloneChunkStreamer& StandaloneChunkStreamer::Instance() noexcept {
    static StandaloneChunkStreamer inst;
    return inst;
}

bool StandaloneChunkStreamer::Install(
    RuntimeBridge*        bridge,
    const BedrockOffsets& offsets,
    void (*logFn)(const char*)
) noexcept {
    if (mInstalled.exchange(true, std::memory_order_acq_rel)) return !mDisabledByEnv.load(std::memory_order_relaxed);

    mBridge  = bridge;
    mStructs = offsets.Structs();
    mLogFn   = logFn;
    g_LogFn  = logFn;
    g_Structs = mStructs;

    char envBuf[16]{};
    const DWORD envN = GetEnvironmentVariableA("VIBRANTPT_STANDALONE_CHUNKS", envBuf, sizeof(envBuf));
    if (envN > 0u && envBuf[0] == '0') {
        mDisabledByEnv.store(true, std::memory_order_release);
        if (logFn) logFn("[STANDALONE_CHUNKS] Disabled via VIBRANTPT_STANDALONE_CHUNKS=0");
        return false;
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    mQpcToMs = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    void* target = reinterpret_cast<void*>(offsets.ResolveVA("RenderChunkBuilder::build"));
    if (target == nullptr) {
        if (logFn) logFn("[STANDALONE_CHUNKS] RenderChunkBuilder::build RVA missing; Stage 2 disabled");
        return false;
    }

    if (MH_CreateHook(target, reinterpret_cast<void*>(&DetourRenderChunkBuilderBuild),
                      reinterpret_cast<void**>(&g_OrigRenderChunkBuilderBuild)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        if (logFn) logFn("[STANDALONE_CHUNKS] Failed to hook RenderChunkBuilder::build");
        return false;
    }
    g_BuildHookTarget = target;

    if (logFn) {
        char buf[160]{};
        std::snprintf(buf, sizeof(buf), "[STANDALONE_CHUNKS] Stage 2 active; hooked RenderChunkBuilder::build at %p", target);
        logFn(buf);
    }
    dxr::CutoutAlphaAtlas::Instance().InitializeFromHostExe(logFn);
    StartMeshWorker(bridge, &mStreamedCount, &mLoggedFirstMesh);

    // w66-ao: Install verified Smooth Lighting AO strip detour on RenderChunkBuilder::build_ao
    if (void* aoTarget = reinterpret_cast<void*>(offsets.ResolveVA("RenderChunkBuilder::build_ao")); aoTarget != nullptr) {
        if (MH_CreateHook(aoTarget, reinterpret_cast<void*>(&DetourRenderChunkBuilderBuildAo),
                          reinterpret_cast<void**>(&g_OrigRenderChunkBuilderBuildAo)) == MH_OK &&
            MH_EnableHook(aoTarget) == MH_OK) {
            g_BuildAoHookTarget = aoTarget;
            if (logFn) {
                char abuf[192]{};
                std::snprintf(abuf, sizeof(abuf), "[STANDALONE_AO] Hooked RenderChunkBuilder::build_ao at %p (active=%d)",
                    aoTarget, core::SettingsStore::Instance().StripVanillaVertexAO() ? 1 : 0);
                logFn(abuf);
            }
        }
    }
    // Track 1: Hook verified Tessellator::end (RVA 0x2238370) for zero-heuristic Mojang terrain mesh harvesting
    if (void* tessTarget = reinterpret_cast<void*>(offsets.ResolveVA("Tessellator::end")); tessTarget != nullptr) {
        if (MH_CreateHook(tessTarget, reinterpret_cast<void*>(&DetourTessellatorEnd),
                          reinterpret_cast<void**>(&g_OrigTessellatorEnd)) == MH_OK &&
            MH_EnableHook(tessTarget) == MH_OK) {
            g_TessEndHookTarget = tessTarget;
            if (logFn) {
                char tbuf[192]{};
                std::snprintf(tbuf, sizeof(tbuf), "[TRACK1_HARVEST] Hooked Tessellator::end at %p", tessTarget);
                logFn(tbuf);
            }
        }
    }
    return true;
}

void StandaloneChunkStreamer::Uninstall() noexcept {
    if (!mInstalled.exchange(false, std::memory_order_acq_rel)) return;
    StopMeshWorker();
    if (g_TessEndHookTarget != nullptr) {
        MH_DisableHook(g_TessEndHookTarget);
        MH_RemoveHook(g_TessEndHookTarget);
        g_TessEndHookTarget = nullptr;
    }
    if (g_BuildAoHookTarget != nullptr) {
        MH_DisableHook(g_BuildAoHookTarget);
        MH_RemoveHook(g_BuildAoHookTarget);
        g_BuildAoHookTarget = nullptr;
    }
    if (g_BuildHookTarget != nullptr) {
        MH_DisableHook(g_BuildHookTarget);
        MH_RemoveHook(g_BuildHookTarget);
        g_BuildHookTarget = nullptr;
    }
    g_LatestChunkSource.store(nullptr, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_QueueMutex);
    g_DirtyQueue.clear();
    g_QueuedSet.clear();
    g_BuiltSet.clear();
    g_BlockCacheEpoch.fetch_add(1ull, std::memory_order_acq_rel);
}

void StandaloneChunkStreamer::SetFallbackChunkSource(void* chunkSrc) noexcept {
    if (chunkSrc != nullptr) {
        g_FallbackChunkSource.store(chunkSrc, std::memory_order_release);
        void* prev = g_ActiveDimChunkSource.exchange(chunkSrc, std::memory_order_acq_rel);
        if (prev != nullptr && prev != chunkSrc) {
            g_LatestChunkSource.store(nullptr, std::memory_order_release);
            g_WorldResetPending.store(true, std::memory_order_release);
    g_Track1HarvestLogs.store(0u, std::memory_order_relaxed);
        }
    }
}

int StandaloneChunkStreamer::SampleEyeMedium(const float camPos[3]) noexcept {
    if (mDisabledByEnv.load(std::memory_order_relaxed) || camPos == nullptr) return 0;
    // w49: Prefer Dimension::mChunkSource (full world) over RenderChunkBuilder::mLocalSource (tiny worker window)
    void* chunkSrc = g_ActiveDimChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_FallbackChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_LatestChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) return 0;

    const int32_t bx = static_cast<int32_t>(std::floor(camPos[0]));
    const int32_t by = static_cast<int32_t>(std::floor(camPos[1] + 0.08f));
    const int32_t bz = static_cast<int32_t>(std::floor(camPos[2]));
    const int32_t cx = bx >> 4;
    const int32_t cy = by >> 4;
    const int32_t cz = bz >> 4;

    std::shared_ptr<void> lc = SafeGetExistingChunk(chunkSrc, cx, cz, mStructs.csGetExistingChunkVidx);
    if (!lc) return 0;

    const uint16_t idx = static_cast<uint16_t>(((bx & 15) << 8) | ((bz & 15) << 4) | (by & 15));
    int32_t dummyMin = 0;
    for (uint32_t layer = 0u; layer < 2u; ++layer) {
        const void* stor = ResolveSubChunkStorage(lc.get(), cy, mStructs, dummyMin, layer);
        if (stor == nullptr) continue;
        const void* blk = SafeGetElement(stor, idx, mStructs.scsGetElementVidx);
        if (blk == nullptr) continue;
        char nameBuf[256]{};
        size_t nameLen = 0u;
        bool isFull = false, isOpaque = false;
        uint8_t emit = 0u;
        if (!TryReadBlockRawFields(blk, mStructs, isFull, isOpaque, emit, nameBuf, sizeof(nameBuf), nameLen)) continue;
        const std::string_view tn(nameBuf, nameLen);
        if (tn.find("lava") != std::string_view::npos) return 2;
        if ((tn.find("water") != std::string_view::npos && tn.find("waterlily") == std::string_view::npos) ||
            tn.find("kelp") != std::string_view::npos ||
            tn.find("seagrass") != std::string_view::npos ||
            tn.find("bubble_column") != std::string_view::npos) {
            return 1;
        }
    }
    return 0;
}


void StandaloneChunkStreamer::NotifyBlockChanged(int32_t bx, int32_t by, int32_t bz) noexcept {
    if (mDisabledByEnv.load(std::memory_order_relaxed)) return;
    const int32_t cx = bx >> 4;
    const int32_t cy = by >> 4;
    const int32_t cz = bz >> 4;
    const uint32_t curStreamed = mStreamedCount.load(std::memory_order_relaxed);
    const bool nearPlayerEdit =
        (std::abs(bx - g_CamBlkX.load(std::memory_order_relaxed)) <= 10 &&
         std::abs(bz - g_CamBlkZ.load(std::memory_order_relaxed)) <= 10);
    auto markDirty = [curStreamed, nearPlayerEdit](int32_t qx, int32_t qy, int32_t qz) noexcept {
        if (qy < -8 || qy > 24) return;
        const SubchunkKey k{ qx, qy, qz };
        std::lock_guard<std::mutex> lk(g_QueueMutex);
        if (nearPlayerEdit && g_HasSeededOnce && curStreamed >= 200u && g_EditDiagLogs.fetch_add(1u, std::memory_order_relaxed) < 12u && g_LogFn != nullptr) {
            const bool wb = (g_BuiltSet.find(k) != g_BuiltSet.end());
            const bool wq = (g_QueuedSet.find(k) != g_QueuedSet.end());
            auto eit = g_EmptyBuildCounts.find(k);
            const uint32_t ec = (eit != g_EmptyBuildCounts.end()) ? eit->second : 0u;
            char ebuf[192]{};
            std::snprintf(ebuf, sizeof(ebuf), "[CHUNK_EDIT_DIAG] key=(%d,%d,%d) wasBuilt=%d wasQueued=%d emptyCnt=%u dirtySz=%zu builtSz=%zu",
                qx, qy, qz, wb ? 1 : 0, wq ? 1 : 0, ec, g_DirtyQueue.size(), g_BuiltSet.size());
            g_LogFn(ebuf);
        }
        g_BuiltSet.erase(k);
        g_EmptyBuildCounts.erase(k);
        g_EmptyRetryFrame.erase(k);
        g_SettledEmptySet.erase(k);
        g_BlockEditKeys.insert(k);
        if (g_QueuedSet.find(k) == g_QueuedSet.end() && g_DirtyQueue.size() < 8192u) {
            g_QueuedSet.insert(k);
            g_DirtyQueue.push_front(k);
        }
    };
    markDirty(cx, cy, cz);
    const int32_t lx = bx & 15;
    const int32_t ly = by & 15;
    const int32_t lz = bz & 15;
    if (lx == 0)  markDirty(cx - 1, cy, cz);
    if (lx == 15) markDirty(cx + 1, cy, cz);
    if (ly == 0)  markDirty(cx, cy - 1, cz);
    if (ly == 15) markDirty(cx, cy + 1, cz);
    if (lz == 0)  markDirty(cx, cy, cz - 1);
    if (lz == 15) markDirty(cx, cy, cz + 1);
    EnqueueLiveLodChunk(cx, cz, true);
}

namespace {
std::atomic<int32_t> g_BiomeHashOff{ -1 };

bool IsValidBiomeIdent(const char* s, size_t n) noexcept {
    if (n < 3u || n > 40u) return false;
    bool hasAlpha = false;
    for (size_t i = 0u; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 97u && c <= 122u) { hasAlpha = true; continue; }
        if (c == 95u || (c >= 48u && c <= 57u)) continue;
        return false;
    }
    return hasAlpha;
}

std::atomic<uint32_t> g_BiomeProbeAttempts{ 0u };
std::atomic<int32_t>  g_BiomePtrDeref{ 0 };

inline bool MatchesBedrockFnv64(const char* s, size_t n, uint64_t stored) noexcept {
    if (n == 0u || stored == 0ull) return false;
    uint64_t h1a = 0xCBF29CE484222325ull;
    uint64_t h1  = 0xCBF29CE484222325ull;
    for (size_t i = 0u; i < n; ++i) {
        const uint64_t c = static_cast<uint64_t>(static_cast<unsigned char>(s[i]));
        h1a = (h1a ^ c) * 0x100000001B3ull;
        h1  = (h1 * 0x100000001B3ull) ^ c;
    }
    return (stored == h1a) || (stored == h1);
}

bool SafeReadHashedStringChecked(const uint8_t* hsBase, char* outBuf, size_t outCap, size_t& outLen) noexcept {
    outLen = 0u;
    if (!vibrantpt::core::IsReadableUserMemory(hsBase, 40u, 7u)) return false;
    const uint64_t storedHash = *reinterpret_cast<const uint64_t*>(hsBase);
    if (storedHash == 0ull) return false;
    const uint8_t* strBase = hsBase + 8u;
    const size_t size = *reinterpret_cast<const size_t*>(strBase + 16u);
    const size_t res  = *reinterpret_cast<const size_t*>(strBase + 24u);
    if (size < 3u || size >= outCap || size > 48u || res < size || res > 256u) return false;
    const char* chars = (res >= 16u) ? *reinterpret_cast<const char* const*>(strBase) : reinterpret_cast<const char*>(strBase);
    if (!vibrantpt::core::IsReadableUserMemory(chars, size, 0u)) return false;
    std::memcpy(outBuf, chars, size);
    outBuf[size] = static_cast<char>(0);
    if (!IsValidBiomeIdent(outBuf, size)) return false;
    if (!MatchesBedrockFnv64(outBuf, size, storedHash)) return false;
    outLen = size;
    return true;
}

bool TryReadBiomeNameFromChunk(
    const void* lcPtr, int32_t bx, int32_t by, int32_t bz,
    const BedrockStructOffsets& st, char* outBuf, size_t outCap, size_t& outLen
) noexcept {
    outLen = 0u;
    if (!vibrantpt::core::IsLikelyUserPtr(lcPtr, 7u)) return false;
    const int32_t cachedHash = g_BiomeHashOff.load(std::memory_order_acquire);
    __try {
        const auto* lc = static_cast<const uint8_t*>(lcPtr);
        const int32_t minY = *reinterpret_cast<const int32_t*>(lc + st.lcMin + 4u);
        const int32_t maxY = *reinterpret_cast<const int32_t*>(lc + st.lcMax + 4u);
        if (minY < -128 || maxY > 512 || maxY <= minY) return false;
        const int32_t clampedY = (by < minY) ? minY : ((by >= maxY) ? (maxY - 1) : by);
        const int32_t rawSubIdx = (clampedY - minY) >> 4;
        if (rawSubIdx < 0) return false;

        // Verified on 1.26.7003.0 (0x3D8C6C0): LevelChunk::mBiomes.mBiomeSubchunks is at +0x440,
        // and pruneBiomesAboveHeightmap trims its length to the highest non-air subchunk!
        const int32_t vecOff = static_cast<int32_t>(st.lcBiomeSubchunks);
        if (!vibrantpt::core::IsReadableUserMemory(lc + vecOff, 16u, 7u)) return false;
        const auto* beg = *reinterpret_cast<const void* const* const*>(lc + vecOff);
        const auto* end = *reinterpret_cast<const void* const* const*>(lc + vecOff + 8u);
        if (!vibrantpt::core::IsLikelyUserPtr(beg, 7u) || end <= beg) return false;
        const size_t cnt = static_cast<size_t>(end - beg);
        if (cnt == 0u || cnt > 48u) return false;

        // Clamp to pruned biome stack height and walk down to highest non-null SubChunkStorage<Biome>
        size_t useSub = (static_cast<size_t>(rawSubIdx) < cnt) ? static_cast<size_t>(rawSubIdx) : (cnt - 1u);
        const void* biomeStor = nullptr;
        for (size_t s = useSub + 1u; s-- > 0u; ) {
            if (vibrantpt::core::IsReadableUserMemory(beg + s, 8u, 7u) && vibrantpt::core::IsLikelyUserPtr(beg[s], 7u)) {
                biomeStor = beg[s];
                break;
            }
        }
        if (biomeStor == nullptr) return false;
        const uint16_t idx = static_cast<uint16_t>(((bx & 15) << 8) | ((bz & 15) << 4) | (clampedY & 15));
        const void* elemPtr = SafeGetElement(biomeStor, idx, st.scsGetElementVidx);
        if (!vibrantpt::core::IsLikelyUserPtr(elemPtr, 7u)) return false;

        if (cachedHash >= 0) {
            const uint8_t* bp = static_cast<const uint8_t*>(elemPtr);
            if (g_BiomePtrDeref.load(std::memory_order_acquire) != 0) {
                if (!vibrantpt::core::IsReadableUserMemory(elemPtr, 8u, 7u)) return false;
                const void* inner = *reinterpret_cast<const void* const*>(elemPtr);
                if (!vibrantpt::core::IsLikelyUserPtr(inner, 7u)) return false;
                bp = static_cast<const uint8_t*>(inner);
            }
            size_t len = 0u;
            if (ReadStdStringRawNoSeh(bp + cachedHash + 8u, outBuf, outCap, len) && IsValidBiomeIdent(outBuf, len)) {
                outLen = len;
                return true;
            }
            return false;
        }
        const void* candBases[2] = { elemPtr, nullptr };
        if (vibrantpt::core::IsReadableUserMemory(elemPtr, 8u, 7u)) {
            const void* inner = *reinterpret_cast<const void* const*>(elemPtr);
            if (vibrantpt::core::IsLikelyUserPtr(inner, 7u)) candBases[1] = inner;
        }
        // w47: Exact Biome name std::string at +0x198 (verified via 1.26.7003.0 Biome dtor RVA 0xC52B40)
        if (vibrantpt::core::IsReadableUserMemory(elemPtr, st.biomeNameDirect + 0x28u, 7u)) {
            const auto* bpDirect = static_cast<const uint8_t*>(elemPtr) + st.biomeNameDirect;
            const size_t bSize = *reinterpret_cast<const size_t*>(bpDirect + 16u);
            const size_t bRes  = *reinterpret_cast<const size_t*>(bpDirect + 24u);
            if (bSize >= 3u && bSize <= 48u && bRes >= bSize && bRes <= 256u) {
                const char* bChars = (bRes >= 16u) ? *reinterpret_cast<const char* const*>(bpDirect) : reinterpret_cast<const char*>(bpDirect);
                if (vibrantpt::core::IsReadableUserMemory(bChars, bSize, 0u)) {
                    char rawBio[64]{};
                    std::memcpy(rawBio, bChars, bSize);
                    rawBio[bSize] = 0;
                    bool validName = true;
                    for (size_t ci = 0u; ci < bSize; ++ci) {
                        const char ch = rawBio[ci];
                        const bool ok = (ch >= 97 && ch <= 122) || (ch >= 48 && ch <= 57) || (ch == 95) || (ch == 58);
                        if (!ok) { validName = false; break; }
                    }
                    if (validName) {
                        const char* clean = rawBio;
                        size_t cleanLen = bSize;
                        if (cleanLen > 10u && std::strncmp(rawBio, "minecraft:", 10u) == 0) {
                            clean += 10u;
                            cleanLen -= 10u;
                        }
                        if (cleanLen > 0u && cleanLen < outCap) {
                            std::memcpy(outBuf, clean, cleanLen + 1u);
                            outLen = cleanLen;
                            static std::atomic<bool> sBioLockedLog{ false };
                            if (!sBioLockedLog.exchange(true, std::memory_order_acq_rel) && g_LogFn != nullptr) {
                                char lbuf[160]{};
                                std::snprintf(lbuf, sizeof(lbuf), "[STANDALONE_BIOME] Locked Biome+0x198 direct name=(%s)", outBuf);
                                g_LogFn(lbuf);
                            }
                            return true;
                        }
                    }
                }
            }
        }
        if (g_BiomeProbeAttempts.load(std::memory_order_relaxed) < 64u) { g_BiomeProbeAttempts.fetch_add(1u, std::memory_order_relaxed);
        for (int deref = 0; deref < 2; ++deref) {
            if (candBases[deref] == nullptr) continue;
            const auto* bp = static_cast<const uint8_t*>(candBases[deref]);
            for (int32_t off = 0x08; off <= 0x600; off += 4) {
                size_t len = 0u;
                if (SafeReadHashedStringChecked(bp + off, outBuf, outCap, len)) {
                    g_BiomePtrDeref.store(deref, std::memory_order_release);
                    g_BiomeHashOff.store(off, std::memory_order_release);
                    outLen = len;
                    if (g_LogFn != nullptr) {
                        char lbuf[160]{};
                        std::snprintf(lbuf, sizeof(lbuf), "[STANDALONE_BIOME_PROBE] Auto-discovered Biome::mHash at +0x%X deref=%d (%s)", off, deref, outBuf);
                        g_LogFn(lbuf);
                    }
                    return true;
                }
            }
        }
        }
        // Fallback: LevelChunk::mBiomes.m2DBiomes[256] (uint16_t BiomeIdType at LevelChunk + 0x240)
        const uint16_t bId2d = *reinterpret_cast<const uint16_t*>(lc + st.lc2dBiomes + static_cast<size_t>(((bz & 15) << 4) | (bx & 15)) * 2u);
        static std::atomic<bool> sBioDiagLogged{ false };
        if (!sBioDiagLogged.exchange(true, std::memory_order_acq_rel) && g_LogFn != nullptr) {
            char dbuf[192]{};
            uint64_t eq[4]{}; if (vibrantpt::core::IsReadableUserMemory(elemPtr, 32u, 7u)) { std::memcpy(eq, elemPtr, 32u); } std::snprintf(dbuf, sizeof(dbuf), "[STANDALONE_BIOME_DIAG] cnt=%zu stor=%p elem=%p bId2d=%u q0=%llX q1=%llX q2=%llX q3=%llX", cnt, biomeStor, elemPtr, static_cast<unsigned>(bId2d), (unsigned long long)eq[0], (unsigned long long)eq[1], (unsigned long long)eq[2], (unsigned long long)eq[3]);
            g_LogFn(dbuf);
        }
        const char* mapped = nullptr;
        switch (bId2d) {
        case 0u: case 24u: case 42u: case 43u: case 44u: case 45u: case 46u: case 47u: case 48u: case 49u: mapped = "ocean"; break;
        case 1u: case 129u: mapped = "plains"; break;
        case 2u: case 17u: case 130u: mapped = "desert"; break;
        case 3u: case 34u: case 131u: mapped = "extreme_hills"; break;
        case 4u: case 18u: case 132u: mapped = "forest"; break;
        case 5u: case 19u: case 30u: case 31u: case 32u: case 33u: case 133u: case 158u: mapped = "taiga"; break;
        case 6u: case 134u: mapped = "swampland"; break;
        case 7u: case 11u: mapped = "river"; break;
        case 8u: mapped = "hell"; break;
        case 9u: mapped = "the_end"; break;
        case 12u: case 13u: case 140u: mapped = "ice_plains"; break;
        case 14u: case 15u: mapped = "mushroom_island"; break;
        case 16u: case 25u: case 26u: mapped = "beach"; break;
        case 21u: case 22u: case 23u: case 148u: case 149u: case 168u: case 169u: mapped = "jungle"; break;
        case 27u: case 28u: case 155u: mapped = "birch_forest"; break;
        case 29u: case 157u: mapped = "roofed_forest"; break;
        case 35u: case 36u: case 163u: case 164u: mapped = "savanna"; break;
        case 37u: case 38u: case 39u: case 165u: case 166u: case 167u: mapped = "mesa"; break;
        case 178u: mapped = "soulsand_valley"; break;
        case 179u: mapped = "crimson_forest"; break;
        case 180u: mapped = "warped_forest"; break;
        case 181u: mapped = "basalt_deltas"; break;
        case 182u: mapped = "meadow"; break;
        case 183u: mapped = "grove"; break;
        case 184u: mapped = "snowy_slopes"; break;
        case 185u: mapped = "jagged_peaks"; break;
        case 186u: mapped = "frozen_peaks"; break;
        case 187u: mapped = "stony_peaks"; break;
        case 188u: mapped = "lush_caves"; break;
        case 189u: mapped = "dripstone_caves"; break;
        case 190u: mapped = "deep_dark"; break;
        case 191u: mapped = "mangrove_swamp"; break;
        case 192u: mapped = "cherry_grove"; break;
        case 193u: mapped = "pale_garden"; break;
        default: break;
        }
        if (mapped != nullptr) {
            const size_t ml = std::strlen(mapped);
            if (ml < outCap) { std::memcpy(outBuf, mapped, ml + 1u); outLen = ml; return true; }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
struct LiveLodBlockVisual {
    uint8_t r           = 0u;
    uint8_t g           = 0u;
    uint8_t b           = 0u;
    uint8_t flags       = 0u; // BEDROCK_LOD_LIVE_COL_FLAG_*
    uint8_t tintMode    = 0u; // 0=none, 1=grass, 2=foliage, 3=spruce, 4=birch
    uint8_t blockLight4 = 0u; // 0..15
    uint8_t specialKind = 0u; // 0=normal, 1=thinWarmEmitter, 2=thinCoolEmitter, 3=pinkPetals, 4=clientPlaceholder
};

thread_local std::unordered_map<const void*, LiveLodBlockVisual> g_LiveLodBlockCache;
thread_local uint64_t                                            g_LiveLodBlockCacheEpoch = 0ull;
thread_local uint32_t                                            g_LiveLodBlockPackEpoch  = 0u;

LiveLodBlockVisual ClassifyBlockForLiveLod(const void* blkPtr, const BedrockStructOffsets& st) noexcept {
    if (blkPtr == nullptr) return {};
    const BedrockHostApiV2* hostV2 = QueryHostApiV2Streamer();
    const uint32_t curPackEp = (hostV2 != nullptr && hostV2->GetBlockVisualEpoch != nullptr) ? hostV2->GetBlockVisualEpoch() : 0u;
    const uint64_t ep = g_BlockCacheEpoch.load(std::memory_order_acquire);
    if (g_LiveLodBlockCacheEpoch != ep || g_LiveLodBlockPackEpoch != curPackEp) {
        g_LiveLodBlockCache.clear();
        g_LiveLodBlockCacheEpoch = ep;
        g_LiveLodBlockPackEpoch  = curPackEp;
    }
    if (auto it = g_LiveLodBlockCache.find(blkPtr); it != g_LiveLodBlockCache.end()) {
        return it->second;
    }

    char nameBuf[256]{};
    size_t nameLen = 0u;
    bool isFull = false, isOpaque = false;
    uint8_t rawEmit = 0u;
    if (!TryReadBlockRawFields(blkPtr, st, isFull, isOpaque, rawEmit, nameBuf, sizeof(nameBuf), nameLen)) {
        return {};
    }
    std::string_view fn(nameBuf, nameLen);
    if (fn.size() > 10u && fn.substr(0u, 10u) == "minecraft:") fn.remove_prefix(10u);

    LiveLodBlockVisual v{};
    constexpr uint8_t S = BEDROCK_LOD_LIVE_COL_FLAG_SOLID;
    constexpr uint8_t W = BEDROCK_LOD_LIVE_COL_FLAG_WATER;
    constexpr uint8_t F = BEDROCK_LOD_LIVE_COL_FLAG_FOLIAGE;
    constexpr uint8_t E = BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE;
    constexpr uint8_t C = BEDROCK_LOD_LIVE_COL_FLAG_COOL_LIGHT;
    constexpr uint8_t G = BEDROCK_LOD_LIVE_COL_FLAG_GRASS_SIDE;

    auto has = [&](std::string_view sub) noexcept { return fn.find(sub) != std::string_view::npos; };
    auto storeAndReturn = [&](LiveLodBlockVisual res) noexcept {
        // Layer active resource-pack RGB24 & pre-colored leaf/block textures from BedrockInjector BlockVisualRegistry!
        // Preserves pre-colored textures (e.g. Autumn Forest red/orange/gold leaves, custom terracotta/stone/wood)
        // in live chunk capture so LivePatchLoop never overwrites custom pack colors with vanilla green!
        if (res.specialKind == 0u && (res.flags & S) != 0u && (res.flags & W) == 0u &&
            hostV2 != nullptr && hostV2->QueryBlockVisualByName != nullptr && nameLen > 0u) {
            BedrockHostBlockVisualV2 packVis{};
            if (hostV2->QueryBlockVisualByName(nameBuf, &packVis) != 0 && packVis.valid != 0u && packVis.topRgb24 != 0u) {
                const uint8_t pr = static_cast<uint8_t>((packVis.topRgb24 >> 16u) & 0xFFu);
                const uint8_t pg = static_cast<uint8_t>((packVis.topRgb24 >> 8u)  & 0xFFu);
                const uint8_t pb = static_cast<uint8_t>( packVis.topRgb24         & 0xFFu);
                if (packVis.tintMode == 0u) {
                    res.r        = pr;
                    res.g        = pg;
                    res.b        = pb;
                    res.tintMode = 0u; // Pre-colored pack texture: do NOT overwrite with vanilla biome colormap!
                } else if (res.tintMode == 0u) {
                    res.r = pr;
                    res.g = pg;
                    res.b = pb;
                }
            }
        }
        if (g_LiveLodBlockCache.size() > 8192u) g_LiveLodBlockCache.clear();
        g_LiveLodBlockCache.emplace(blkPtr, res);
        return res;
    };

    if (fn == "pink_petals") {
        return storeAndReturn(LiveLodBlockVisual{ 244u, 167u, 193u, 0u, 0u, 0u, 3u });
    }
    // Thin emitters: keep ground height, stamp blockLight4 (14..15) + warm/cool tint + 3x3 halo
    if (fn == "end_rod") {
        return storeAndReturn(LiveLodBlockVisual{ 235u, 228u, 248u, C, 0u, 14u, 2u });
    }
    if (fn == "soul_torch" || fn == "soul_wall_torch" || fn == "soul_lantern" ||
        fn == "soul_campfire") {
        DecodedBlockStates ds{};
        const bool hasStates = TryReadBlockStatesSafe(blkPtr, ds);
        if (has("campfire") && hasStates && ds.extinguished) {
            return storeAndReturn(LiveLodBlockVisual{});
        }
        // Hanging soul lanterns (e.g. under airship hulls/gondolas) emit as compact solid glowing blocks!
        if (fn == "soul_lantern" && hasStates && ds.hanging) {
            return storeAndReturn(LiveLodBlockVisual{ 115u, 224u, 255u, static_cast<uint8_t>(S | E | C), 0u, 15u, 0u });
        }
        return storeAndReturn(LiveLodBlockVisual{ 115u, 224u, 255u, C, 0u, 14u, 2u });
    }
    if (fn == "torch" || fn == "wall_torch" || fn == "lantern" || fn == "campfire") {
        DecodedBlockStates ds{};
        const bool hasStates = TryReadBlockStatesSafe(blkPtr, ds);
        if (has("campfire") && hasStates && ds.extinguished) {
            return storeAndReturn(LiveLodBlockVisual{});
        }
        // Hanging lanterns (e.g. under airship gondolas/rigging) emit as solid glowing blocks so mid-air lights stay intact!
        if (fn == "lantern" && hasStates && ds.hanging) {
            return storeAndReturn(LiveLodBlockVisual{ 255u, 196u, 96u, static_cast<uint8_t>(S | E), 0u, 15u, 0u });
        }
        const uint8_t lvl = (fn == "lantern" || fn == "campfire") ? 15u : 14u;
        return storeAndReturn(LiveLodBlockVisual{ 255u, 186u, 86u, 0u, 0u, lvl, 1u });
    }
    // Unreceived client subchunk placeholders (Bedrock 1.26 SubChunkRequestMode):
    // MUST NEVER be treated as solid (136,134,128) cubes! Mark specialKind=4 so CaptureLiveLodChunkSnapshot skips/retries.
    if (fn == "client_request_placeholder_block" || fn == "unknown" || fn == "reserved6" ||
        fn == "info_update" || fn == "info_update2" || fn == "moving_block" || fn == "movingblock" ||
        has("placeholder")) {
        return storeAndReturn(LiveLodBlockVisual{ 0u, 0u, 0u, 0u, 0u, 0u, 4u });
    }
    // Air, invisible admin blocks & tiny non-structural flora
    if (fn.empty() || fn == "air" || fn == "cave_air" || fn == "void_air" || fn == "structure_void" ||
        fn == "barrier" || fn == "invisible_bedrock" || fn == "border_block" ||
        fn == "structure_block" || fn == "jigsaw" || fn == "allow" || fn == "deny" ||
        fn == "light_block" || fn.find("light_block_") == 0u ||
        fn == "short_grass" || fn == "tall_grass" || fn == "tallgrass" || fn == "fern" ||
        fn == "large_fern" || fn == "deadbush" || fn == "seagrass" || fn == "kelp" ||
        fn == "snow_layer" || fn == "vine" || fn == "glow_lichen" || fn == "rail" ||
        fn == "redstone_wire" || fn == "carpet" || has("_carpet") || has("_banner") || has("_sign") ||
        fn == "sign" || fn == "wall_sign" || fn == "standing_sign" || fn == "banner" ||
        has("_flower") || fn == "dandelion" ||
        fn == "poppy" || fn == "double_plant" || fn == "sapling" || fn == "sugar_cane" ||
        fn == "reeds" || fn == "wheat" || fn == "carrots" || fn == "potatoes") {
        return storeAndReturn(LiveLodBlockVisual{});
    }
    // Water
    if (fn == "water" || fn == "flowing_water" || fn == "bubble_column") {
        return storeAndReturn(LiveLodBlockVisual{ 45u, 115u, 210u, W, 0u, 0u, 0u });
    }
    // Full-block emitters
    if (fn == "lava" || fn == "flowing_lava") {
        return storeAndReturn(LiveLodBlockVisual{ 244u, 112u, 28u, static_cast<uint8_t>(S | E), 0u, 15u, 0u });
    }
    if (fn == "sea_lantern" || fn == "beacon" || fn == "pearlescent_froglight") {
        return storeAndReturn(LiveLodBlockVisual{ 176u, 232u, 240u, static_cast<uint8_t>(S | E | C), 0u, 15u, 0u });
    }
    if (fn == "crying_obsidian") {
        return storeAndReturn(LiveLodBlockVisual{ 112u, 54u, 198u, static_cast<uint8_t>(S | E | C), 0u, 15u, 0u });
    }
    if (fn == "glowstone" || fn == "shroomlight" || fn == "ochre_froglight" || fn == "verdant_froglight" ||
        fn == "lit_redstone_lamp" || fn == "jack_o_lantern" || fn == "lit_pumpkin") {
        return storeAndReturn(LiveLodBlockVisual{ 244u, 206u, 120u, static_cast<uint8_t>(S | E), 0u, 15u, 0u });
    }
    if (fn == "redstone_lamp") {
        const bool lit = (rawEmit > 0u);
        return storeAndReturn(lit
            ? LiveLodBlockVisual{ 244u, 206u, 120u, static_cast<uint8_t>(S | E), 0u, 15u, 0u }
            : LiveLodBlockVisual{ 108u, 74u, 48u, S, 0u, 0u, 0u });
    }
    if (has("copper_bulb")) {
        DecodedBlockStates ds{};
        const bool lit = TryReadBlockStatesSafe(blkPtr, ds) ? ds.litBit : (rawEmit > 0u);
        if (lit) return storeAndReturn(LiveLodBlockVisual{ 244u, 188u, 96u, static_cast<uint8_t>(S | E), 0u, 15u, 0u });
        return storeAndReturn(LiveLodBlockVisual{ 168u, 108u, 82u, S, 0u, 0u, 0u });
    }
    if (fn == "magma") {
        return storeAndReturn(LiveLodBlockVisual{ 210u, 84u, 30u, static_cast<uint8_t>(S | E), 0u, 15u, 0u });
    }

    // Terrain & foliage
    if (fn == "grass_block" || fn == "grass") return storeAndReturn(LiveLodBlockVisual{ 145u, 189u, 89u, static_cast<uint8_t>(S | G), 1u, 0u, 0u });
    if (has("leaves")) {
        if (has("cherry"))   return storeAndReturn(LiveLodBlockVisual{ 244u, 167u, 193u, static_cast<uint8_t>(S | F), 0u, 0u, 0u });
        if (has("pale_oak")) return storeAndReturn(LiveLodBlockVisual{ 135u, 141u, 118u, static_cast<uint8_t>(S | F), 0u, 0u, 0u });
        if (has("spruce"))   return storeAndReturn(LiveLodBlockVisual{ 97u, 153u, 97u, static_cast<uint8_t>(S | F), 3u, 0u, 0u });
        if (has("birch"))    return storeAndReturn(LiveLodBlockVisual{ 128u, 167u, 85u, static_cast<uint8_t>(S | F), 4u, 0u, 0u });
        return storeAndReturn(LiveLodBlockVisual{ 119u, 171u, 47u, static_cast<uint8_t>(S | F), 2u, 0u, 0u });
    }
    if (fn == "dirt" || fn == "coarse_dirt" || fn == "rooted_dirt") return storeAndReturn(LiveLodBlockVisual{ 134u, 96u, 67u, S, 0u, 0u, 0u });
    if (fn == "podzol") return storeAndReturn(LiveLodBlockVisual{ 116u, 86u, 46u, S, 0u, 0u, 0u });
    if (fn == "mycelium") return storeAndReturn(LiveLodBlockVisual{ 111u, 99u, 105u, S, 0u, 0u, 0u });
    if (fn == "sand" || fn == "suspicious_sand" || has("sandstone")) return storeAndReturn(LiveLodBlockVisual{ 219u, 207u, 163u, S, 0u, 0u, 0u });
    if (fn == "red_sand" || has("red_sandstone")) return storeAndReturn(LiveLodBlockVisual{ 190u, 102u, 33u, S, 0u, 0u, 0u });
    if (fn == "snow" || fn == "powder_snow") return storeAndReturn(LiveLodBlockVisual{ 244u, 250u, 252u, S, 0u, 0u, 0u });
    if (has("ice")) return storeAndReturn(LiveLodBlockVisual{ 141u, 180u, 250u, S, 0u, 0u, 0u });
    if (fn == "gravel") return storeAndReturn(LiveLodBlockVisual{ 131u, 127u, 126u, S, 0u, 0u, 0u });
    if (fn == "clay") return storeAndReturn(LiveLodBlockVisual{ 158u, 164u, 176u, S, 0u, 0u, 0u });
    if (has("deepslate") || fn == "bedrock") return storeAndReturn(LiveLodBlockVisual{ 72u, 72u, 76u, S, 0u, 0u, 0u });
    if (has("granite")) return storeAndReturn(LiveLodBlockVisual{ 149u, 103u, 85u, S, 0u, 0u, 0u });
    if (has("diorite") || fn == "calcite" || has("quartz")) return storeAndReturn(LiveLodBlockVisual{ 220u, 218u, 214u, S, 0u, 0u, 0u });
    if (fn == "decorated_pot") return storeAndReturn(LiveLodBlockVisual{ 148u, 88u, 66u, S, 0u, 0u, 0u });
    if (fn == "end_stone" || fn == "end_bricks" || has("end_stone")) return storeAndReturn(LiveLodBlockVisual{ 218u, 222u, 158u, S, 0u, 0u, 0u });
    if (has("blackstone") || has("basalt") || has("netherite")) return storeAndReturn(LiveLodBlockVisual{ 52u, 48u, 56u, S, 0u, 0u, 0u });
    if (fn == "grindstone") return storeAndReturn(LiveLodBlockVisual{ 142u, 138u, 132u, S, 0u, 0u, 0u });
    if (has("stone") || has("cobble") || has("andesite") || has("tuff")) return storeAndReturn(LiveLodBlockVisual{ 126u, 126u, 126u, S, 0u, 0u, 0u });
    if (fn == "netherrack" || fn == "crimson_nylium") return storeAndReturn(LiveLodBlockVisual{ 112u, 40u, 42u, S, 0u, 0u, 0u });
    if (fn == "warped_nylium") return storeAndReturn(LiveLodBlockVisual{ 42u, 114u, 102u, S, 0u, 0u, 0u });
    if (has("pale_oak")) return storeAndReturn(LiveLodBlockVisual{ 222u, 214u, 206u, S, 0u, 0u, 0u });
    if (has("cherry"))   return storeAndReturn(LiveLodBlockVisual{ 224u, 174u, 170u, S, 0u, 0u, 0u });
    if (has("birch"))    return storeAndReturn(LiveLodBlockVisual{ 204u, 192u, 152u, S, 0u, 0u, 0u });
    if (has("spruce"))   return storeAndReturn(LiveLodBlockVisual{ 106u, 78u, 48u, S, 0u, 0u, 0u });
    if (has("dark_oak")) return storeAndReturn(LiveLodBlockVisual{ 68u, 46u, 26u, S, 0u, 0u, 0u });
    if (has("acacia"))   return storeAndReturn(LiveLodBlockVisual{ 168u, 92u, 52u, S, 0u, 0u, 0u });
    if (has("brick"))    return storeAndReturn(LiveLodBlockVisual{ 150u, 96u, 82u, S, 0u, 0u, 0u });
    if (has("planks") || has("log") || has("wood") || has("oak")) return storeAndReturn(LiveLodBlockVisual{ 162u, 130u, 78u, S, 0u, 0u, 0u });
    if (has("pumpkin")) return storeAndReturn(LiveLodBlockVisual{ 216u, 122u, 24u, S, 0u, 0u, 0u });
    if (has("terracotta") || has("concrete") || has("wool") || has("glass") || has("shulker_box")) {
        if (has("white"))      return storeAndReturn(LiveLodBlockVisual{ 226u, 228u, 230u, S, 0u, 0u, 0u });
        if (has("light_gray") || has("silver")) return storeAndReturn(LiveLodBlockVisual{ 154u, 154u, 148u, S, 0u, 0u, 0u });
        if (has("gray"))       return storeAndReturn(LiveLodBlockVisual{ 72u, 76u, 80u, S, 0u, 0u, 0u });
        if (has("black"))      return storeAndReturn(LiveLodBlockVisual{ 34u, 36u, 40u, S, 0u, 0u, 0u });
        if (has("brown"))      return storeAndReturn(LiveLodBlockVisual{ 118u, 76u, 46u, S, 0u, 0u, 0u });
        if (has("red"))        return storeAndReturn(LiveLodBlockVisual{ 162u, 52u, 46u, S, 0u, 0u, 0u });
        if (has("orange"))     return storeAndReturn(LiveLodBlockVisual{ 226u, 118u, 32u, S, 0u, 0u, 0u });
        if (has("yellow"))     return storeAndReturn(LiveLodBlockVisual{ 234u, 198u, 52u, S, 0u, 0u, 0u });
        if (has("lime"))       return storeAndReturn(LiveLodBlockVisual{ 124u, 196u, 44u, S, 0u, 0u, 0u });
        if (has("green"))      return storeAndReturn(LiveLodBlockVisual{ 82u, 114u, 44u, S, 0u, 0u, 0u });
        if (has("cyan"))       return storeAndReturn(LiveLodBlockVisual{ 36u, 142u, 152u, S, 0u, 0u, 0u });
        if (has("light_blue")) return storeAndReturn(LiveLodBlockVisual{ 92u, 174u, 222u, S, 0u, 0u, 0u });
        if (has("blue"))       return storeAndReturn(LiveLodBlockVisual{ 54u, 68u, 156u, S, 0u, 0u, 0u });
        if (has("purple"))     return storeAndReturn(LiveLodBlockVisual{ 132u, 54u, 176u, S, 0u, 0u, 0u });
        if (has("magenta"))    return storeAndReturn(LiveLodBlockVisual{ 196u, 78u, 182u, S, 0u, 0u, 0u });
        if (has("pink"))       return storeAndReturn(LiveLodBlockVisual{ 224u, 134u, 164u, S, 0u, 0u, 0u });
        if (has("shulker_box")) return storeAndReturn(LiveLodBlockVisual{ 148u, 102u, 148u, S, 0u, 0u, 0u });
        if (has("glass"))      return storeAndReturn(LiveLodBlockVisual{ 188u, 214u, 226u, S, 0u, 0u, 0u });
        return storeAndReturn(LiveLodBlockVisual{ 168u, 156u, 144u, S, 0u, 0u, 0u });
    }
    if (has("oxidized_"))  return storeAndReturn(LiveLodBlockVisual{ 82u, 162u, 132u, S, 0u, 0u, 0u });
    if (has("weathered_")) return storeAndReturn(LiveLodBlockVisual{ 104u, 152u, 110u, S, 0u, 0u, 0u });
    if (has("exposed_"))   return storeAndReturn(LiveLodBlockVisual{ 162u, 124u, 102u, S, 0u, 0u, 0u });
    if (has("copper"))     return storeAndReturn(LiveLodBlockVisual{ 186u, 108u, 78u, S, 0u, 0u, 0u });
    if (has("gold"))       return storeAndReturn(LiveLodBlockVisual{ 238u, 198u, 64u, S, 0u, 0u, 0u });
    if (has("iron"))       return storeAndReturn(LiveLodBlockVisual{ 196u, 198u, 200u, S, 0u, 0u, 0u });
    if (has("obsidian"))   return storeAndReturn(LiveLodBlockVisual{ 32u, 22u, 48u, S, 0u, 0u, 0u });
    if (has("prismarine")) return storeAndReturn(LiveLodBlockVisual{ 98u, 168u, 156u, S, 0u, 0u, 0u });
    if (has("purpur"))     return storeAndReturn(LiveLodBlockVisual{ 168u, 124u, 168u, S, 0u, 0u, 0u });
    if (has("blackstone") || has("basalt") || has("netherite")) return storeAndReturn(LiveLodBlockVisual{ 52u, 48u, 56u, S, 0u, 0u, 0u });
    if (has("crimson"))    return storeAndReturn(LiveLodBlockVisual{ 124u, 52u, 76u, S, 0u, 0u, 0u });
    if (has("warped"))     return storeAndReturn(LiveLodBlockVisual{ 44u, 118u, 114u, S, 0u, 0u, 0u });
    if (has("mangrove"))   return storeAndReturn(LiveLodBlockVisual{ 118u, 54u, 48u, S, 0u, 0u, 0u });
    if (has("bamboo"))     return storeAndReturn(LiveLodBlockVisual{ 198u, 178u, 88u, S, 0u, 0u, 0u });
    if (has("jungle"))     return storeAndReturn(LiveLodBlockVisual{ 162u, 118u, 84u, S, 0u, 0u, 0u });
    // Airship gondola, engine & rigging detail blocks (non-full structural blocks previously skipped as air)
    if (has("anvil") || fn == "cauldron" || fn == "hopper") {
        return storeAndReturn(LiveLodBlockVisual{ 68u, 68u, 72u, S, 0u, 0u, 0u });
    }
    if (fn == "bell") {
        return storeAndReturn(LiveLodBlockVisual{ 238u, 198u, 68u, S, 0u, 0u, 0u });
    }
    if (fn == "grindstone") {
        return storeAndReturn(LiveLodBlockVisual{ 142u, 138u, 132u, S, 0u, 0u, 0u });
    }
    if (fn == "lectern" || fn == "composter" || has("chest") || fn == "scaffolding") {
        if (fn == "ender_chest") return storeAndReturn(LiveLodBlockVisual{ 38u, 48u, 58u, S, 0u, 0u, 0u });
        return storeAndReturn(LiveLodBlockVisual{ 156u, 122u, 74u, S, 0u, 0u, 0u });
    }
    if (fn == "lightning_rod") {
        return storeAndReturn(LiveLodBlockVisual{ 186u, 108u, 78u, S, 0u, 0u, 0u });
    }
    const bool isStructuralPartial = has("stairs") || has("slab") || has("fence") || has("trapdoor") || has("door") || has("grate") || has("chain") || has("bars") ||
                                     (has("wall") && !has("sign") && !has("banner") && !has("torch") && !has("fan"));
    if (isOpaque || isFull || isStructuralPartial) {
        static std::atomic<uint32_t> sUnknownLogCount{ 0u };
        if (!isStructuralPartial && sUnknownLogCount.fetch_add(1u, std::memory_order_relaxed) < 8u && g_LogFn != nullptr) {
            char ubuf[192]{};
            std::snprintf(ubuf, sizeof(ubuf), "[LIVE_LOD_UNKNOWN_BLK] name=\"%.*s\" full=%d opq=%d",
                          static_cast<int>(fn.size()), fn.data(), isFull ? 1 : 0, isOpaque ? 1 : 0);
            g_LogFn(ubuf);
        }
        return storeAndReturn(LiveLodBlockVisual{ 136u, 134u, 128u, S, 0u, 0u, 0u });
    }
    return storeAndReturn(v);
}

thread_local std::unordered_map<const void*, LiveBiomePalette> g_LiveBiomePtrCache;
thread_local uint64_t                                          g_LiveBiomePtrCacheEpoch = 0ull;
thread_local uint32_t                                          g_LiveBiomePackEpoch     = 0u;

LiveBiomePalette ResolveBiomePaletteFromName(std::string_view bn) noexcept {
    auto has = [&](std::string_view sub) noexcept { return bn.find(sub) != std::string_view::npos; };
    if (has("savanna"))                           return { 191u, 183u,  85u, 174u, 164u,  42u, 10u };
    if (has("desert"))                            return { 191u, 183u,  85u, 174u, 164u,  42u, 10u };
    if (has("badlands") || has("mesa"))           return { 144u, 129u,  77u, 158u, 129u,  77u,  0u };
    if (has("swamp") || has("mangrove"))          return { 106u, 112u,  57u, 106u, 112u,  57u,  1u };
    if (has("jungle") || has("bamboo"))           return {  89u, 201u,  60u,  48u, 187u,  11u, 11u };
    if (has("snow") || has("frozen") || has("ice") || has("cold_taiga") || has("cold_beach") ||
        has("grove") || has("jagged_peaks"))      return { 128u, 180u, 151u,  96u, 161u, 123u,  9u };
    if (has("taiga") || has("spruce") || has("redwood") || has("pine"))
                                                  return { 134u, 183u, 131u, 104u, 164u, 100u,  8u };
    if (has("extreme_hills") || has("windswept")) return { 138u, 182u, 137u, 109u, 163u, 107u,  0u };
    if (has("dark_forest") || has("roofed"))      return {  80u, 122u,  50u,  89u, 174u,  48u,  0u };
    if (has("birch"))                             return { 136u, 187u, 103u, 106u, 173u,  65u,  0u };
    if (has("cherry"))                            return { 182u, 219u,  97u, 182u, 219u,  97u,  6u };
    if (has("pale_garden"))                       return { 119u, 130u, 114u, 135u, 141u, 118u,  7u };
    if (has("meadow"))                            return { 131u, 187u, 109u,  99u, 169u,  72u,  5u };
    if (has("forest"))                            return { 121u, 192u,  90u,  89u, 174u,  48u,  0u };
    if (has("warm_ocean"))                        return { 142u, 185u, 113u, 113u, 167u,  77u,  2u };
    if (has("lukewarm_ocean"))                    return { 142u, 185u, 113u, 113u, 167u,  77u,  3u };
    if (has("cold_ocean"))                        return { 142u, 185u, 113u, 113u, 167u,  77u,  4u };
    return LiveBiomePalette{};
}

LiveBiomePalette ResolveBiomePaletteFromPtrSafe(const void* biomePtr, const BedrockStructOffsets& st) noexcept {
    if (!vibrantpt::core::IsLikelyUserPtr(biomePtr, 7u)) return LiveBiomePalette{};
    const BedrockHostApiV2* hostV2 = QueryHostApiV2Streamer();
    const uint32_t curPackEp = (hostV2 != nullptr && hostV2->GetBlockVisualEpoch != nullptr) ? hostV2->GetBlockVisualEpoch() : 0u;
    const uint64_t ep = g_BlockCacheEpoch.load(std::memory_order_acquire);
    if (g_LiveBiomePtrCacheEpoch != ep || g_LiveBiomePackEpoch != curPackEp) {
        g_LiveBiomePtrCache.clear();
        g_LiveBiomePtrCacheEpoch = ep;
        g_LiveBiomePackEpoch     = curPackEp;
    }
    if (auto it = g_LiveBiomePtrCache.find(biomePtr); it != g_LiveBiomePtrCache.end()) {
        return it->second;
    }

    LiveBiomePalette pal{};
    uint16_t biomeId = 0xFFFFu;
    __try {
        if (vibrantpt::core::IsReadableUserMemory(biomePtr, st.biomeNameDirect + 0x20u, 7u)) {
            biomeId = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(biomePtr) + 0x168u);
            const auto* bpDirect = static_cast<const uint8_t*>(biomePtr) + st.biomeNameDirect;
            const size_t bSize = *reinterpret_cast<const size_t*>(bpDirect + 16u);
            const size_t bRes  = *reinterpret_cast<const size_t*>(bpDirect + 24u);
            if (bSize >= 3u && bSize <= 64u && bRes >= bSize && bRes <= 256u) {
                const char* bChars = (bRes >= 16u)
                    ? *reinterpret_cast<const char* const*>(bpDirect)
                    : reinterpret_cast<const char*>(bpDirect);
                if (vibrantpt::core::IsReadableUserMemory(bChars, bSize, 0u)) {
                    char nameBuf[72]{};
                    std::memcpy(nameBuf, bChars, bSize);
                    nameBuf[bSize] = '\0';
                    std::string_view sv(nameBuf, bSize);
                    if (sv.size() > 10u && sv.substr(0u, 10u) == "minecraft:") sv.remove_prefix(10u);
                    pal = ResolveBiomePaletteFromName(sv);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pal = LiveBiomePalette{};
    }
    // Layer active resource-pack biome grass/foliage colormap from BedrockInjector BlockVisualRegistry!
    if (biomeId != 0xFFFFu && hostV2 != nullptr && hostV2->QueryBiomeVisualById != nullptr) {
        BedrockHostBiomeVisualV2 bv{};
        if (hostV2->QueryBiomeVisualById(biomeId, &bv) != 0) {
            if (bv.grassRgb24 != 0u) {
                pal.gr = static_cast<uint8_t>((bv.grassRgb24 >> 16u) & 0xFFu);
                pal.gg = static_cast<uint8_t>((bv.grassRgb24 >> 8u)  & 0xFFu);
                pal.gb = static_cast<uint8_t>( bv.grassRgb24         & 0xFFu);
            }
            if (bv.foliageRgb24 != 0u) {
                pal.fr = static_cast<uint8_t>((bv.foliageRgb24 >> 16u) & 0xFFu);
                pal.fg = static_cast<uint8_t>((bv.foliageRgb24 >> 8u)  & 0xFFu);
                pal.fb = static_cast<uint8_t>( bv.foliageRgb24         & 0xFFu);
            }
        }
    }
    if (g_LiveBiomePtrCache.size() > 512u) g_LiveBiomePtrCache.clear();
    g_LiveBiomePtrCache.emplace(biomePtr, pal);
    return pal;
}

// Reads real 3D Biome subchunk pointers from LevelChunk::mBiomes.mBiomeSubchunks (+0x440, verified on 1.26.7101.0)
// across the 4x4 biome quarts of a chunk (only 16 SafeGetElement lookups/chunk; replaces broken legacy 2D +0x240!).
bool TryReadChunk3dBiomeQuartsSafe(
    const void*                 lcPtr,
    const BedrockStructOffsets& st,
    int32_t                     sampleY,
    LiveBiomePalette            outQuarts[16]
) noexcept {
    if (!vibrantpt::core::IsLikelyUserPtr(lcPtr, 7u)) return false;
    __try {
        const auto* lc = static_cast<const uint8_t*>(lcPtr);
        const int32_t minY = *reinterpret_cast<const int32_t*>(lc + st.lcMin + 4u);
        const int32_t maxY = *reinterpret_cast<const int32_t*>(lc + st.lcMax + 4u);
        if (minY < -128 || maxY > 512 || maxY <= minY) return false;
        const int32_t clampedY  = std::clamp(sampleY, minY, maxY - 1);
        const int32_t rawSubIdx = (clampedY - minY) >> 4;
        if (rawSubIdx < 0) return false;

        const auto* vecPtr = lc + st.lcBiomeSubchunks;
        if (!vibrantpt::core::IsReadableUserMemory(vecPtr, 16u, 7u)) return false;
        const auto* beg = *reinterpret_cast<const void* const* const*>(vecPtr);
        const auto* end = *reinterpret_cast<const void* const* const*>(vecPtr + 8u);
        if (!vibrantpt::core::IsLikelyUserPtr(beg, 7u) || end <= beg) return false;
        const size_t cnt = static_cast<size_t>(end - beg);
        if (cnt == 0u || cnt > 48u) return false;

        size_t useSub = (static_cast<size_t>(rawSubIdx) < cnt) ? static_cast<size_t>(rawSubIdx) : (cnt - 1u);
        const void* biomeStor = nullptr;
        for (size_t s = useSub + 1u; s-- > 0u; ) {
            if (vibrantpt::core::IsReadableUserMemory(beg + s, 8u, 7u) && vibrantpt::core::IsLikelyUserPtr(beg[s], 7u)) {
                biomeStor = beg[s];
                break;
            }
        }
        if (biomeStor == nullptr) return false;

        const uint32_t ly = static_cast<uint32_t>(clampedY & 15);
        for (uint32_t qz = 0u; qz < 4u; ++qz) {
            const uint32_t lz = qz * 4u + 2u;
            for (uint32_t qx = 0u; qx < 4u; ++qx) {
                const uint32_t lx  = qx * 4u + 2u;
                const uint16_t idx = static_cast<uint16_t>((lx << 8u) | (lz << 4u) | ly);
                const void* elem   = SafeGetElement(biomeStor, idx, st.scsGetElementVidx);
                outQuarts[qz * 4u + qx] = ResolveBiomePaletteFromPtrSafe(elem, st);
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ApplyLiveBiomeTint(const LiveBiomePalette& pal, uint8_t tintMode, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    // Multiply biome colormap by vanilla grayscale texture luminance (grass_top ~0.78, oak_leaves ~0.62,
    // spruce_leaves ~0.58, birch_leaves ~0.66) so live-captured trees & grass match native VibrantPT 1:1!
    if (tintMode == 3u) { r = 56u;  g = 89u;  b = 56u;  return; } // spruce (97,153,97) * 0.58
    if (tintMode == 4u) { r = 84u;  g = 110u; b = 56u;  return; } // birch (128,167,85) * 0.66
    if (tintMode == 1u) {
        r = static_cast<uint8_t>((static_cast<uint32_t>(pal.gr) * 199u) / 255u);
        g = static_cast<uint8_t>((static_cast<uint32_t>(pal.gg) * 199u) / 255u);
        b = static_cast<uint8_t>((static_cast<uint32_t>(pal.gb) * 199u) / 255u);
    } else if (tintMode == 2u) {
        r = static_cast<uint8_t>((static_cast<uint32_t>(pal.fr) * 158u) / 255u);
        g = static_cast<uint8_t>((static_cast<uint32_t>(pal.fg) * 158u) / 255u);
        b = static_cast<uint8_t>((static_cast<uint32_t>(pal.fb) * 158u) / 255u);
    }
}

bool CaptureLiveLodChunkSnapshot(
    void*                       chunkSrc,
    int32_t                     cx,
    int32_t                     cz,
    int32_t                     dimId,
    const BedrockStructOffsets& st,
    BedrockLodLiveChunkV1&      outSnap
) noexcept {
    std::shared_ptr<void> lc = SafeGetExistingChunk(chunkSrc, cx, cz, st.csGetExistingChunkVidx);
    if (!lc) return false;

    constexpr int32_t kMinSub = -4;
    constexpr int32_t kMaxSub = 19;
    constexpr int32_t kNumSub = kMaxSub - kMinSub + 1;
    const void* stor0[kNumSub]{};
    const void* stor1[kNumSub]{};
    int32_t minSub = kMaxSub;
    int32_t maxSub = kMinSub;
    int32_t dummyMin = -64;
    uint32_t subchunkMask = 0u;
    bool sawPlaceholderSubchunk = false;
    for (int32_t sy = kMinSub; sy <= kMaxSub; ++sy) {
        const void* s0 = ResolveSubChunkStorage(lc.get(), sy, st, dummyMin, 0u);
        const void* s1 = ResolveSubChunkStorage(lc.get(), sy, st, dummyMin, 1u);
        if (s0 != nullptr) {
            // Probe two opposite corners for Bedrock's unreceived client_request_placeholder_block subchunks
            const void* pA = SafeGetElement(s0, 0u, st.scsGetElementVidx);
            const void* pB = SafeGetElement(s0, static_cast<uint16_t>((15u << 8u) | (15u << 4u) | 15u), st.scsGetElementVidx);
            if ((pA != nullptr && ClassifyBlockForLiveLod(pA, st).specialKind == 4u) ||
                (pB != nullptr && ClassifyBlockForLiveLod(pB, st).specialKind == 4u)) {
                sawPlaceholderSubchunk = true;
                s0 = nullptr;
            }
        }
        if (s0 != nullptr || s1 != nullptr) {
            stor0[sy - kMinSub] = s0;
            stor1[sy - kMinSub] = s1;
            subchunkMask |= (1u << static_cast<uint32_t>(sy - kMinSub));
            if (sy < minSub) minSub = sy;
            if (sy > maxSub) maxSub = sy;
        }
    }
    // If any subchunk in this chunk is still a client placeholder (unreceived from server), abort without
    // poisoning dim_0.sqlite or g_LiveLodSubchunkMask so the chunk retries cleanly once delivered!
    if (sawPlaceholderSubchunk || minSub > maxSub || subchunkMask == 0u) return false;

    // Read real 3D biomes from LevelChunk::mBiomes.mBiomeSubchunks (+0x440) across the chunk's 4x4 biome quarts
    LiveBiomePalette biomeQuarts[16]{};
    const int32_t bioSampleY = std::clamp(maxSub * 16, -64, 319);
    TryReadChunk3dBiomeQuartsSafe(lc.get(), st, bioSampleY, biomeQuarts);

    // Clean pack-neutral biome capture: encrypted-pack shift is graded live on GPU across DL0..DL5 (zero SQLite pollution, zero pop!).

    outSnap.structSize   = sizeof(BedrockLodLiveChunkV1);
    outSnap.chunkX       = cx;
    outSnap.chunkZ       = cz;
    outSnap.dimId        = dimId;
    outSnap.subchunkMask = subchunkMask;
    outSnap.spanCount    = 0u;
    outSnap._pad0        = 0u;

    const bool isNether = (dimId == 1);
    const int32_t yMax  = std::min(maxSub * 16 + 15, isNether ? 121 : 319);
    const int32_t yMin  = minSub * 16;

    uint8_t torchLight[256]{};
    uint8_t torchCool[256]{};
    int16_t torchY[256]{};
    uint8_t pinkPetals[256]{};
    uint32_t validCols = 0u;

    struct LiveColScratch {
        BedrockLodLiveSpanV1 spans[64]{};
        uint32_t             count = 0u;
    };
    static thread_local LiveColScratch tlCols[256];

    auto isWaterSpan = [](const BedrockLodLiveSpanV1& s) noexcept -> bool {
        return (s.flags & BEDROCK_LOD_LIVE_COL_FLAG_WATER) != 0u;
    };
    auto isFoliageSpan = [](const BedrockLodLiveSpanV1& s) noexcept -> bool {
        return (s.flags & BEDROCK_LOD_LIVE_COL_FLAG_FOLIAGE) != 0u;
    };
    auto rgbDiff = [](uint32_t a, uint32_t b) noexcept -> int32_t {
        const int32_t dr = std::abs(static_cast<int32_t>((a >> 16u) & 0xFFu) - static_cast<int32_t>((b >> 16u) & 0xFFu));
        const int32_t dg = std::abs(static_cast<int32_t>((a >> 8u)  & 0xFFu) - static_cast<int32_t>((b >> 8u)  & 0xFFu));
        const int32_t db = std::abs(static_cast<int32_t>( a         & 0xFFu) - static_cast<int32_t>( b         & 0xFFu));
        return dr + dg + db;
    };
    auto eraseAt = [](BedrockLodLiveSpanV1* arr, uint32_t& cnt, uint32_t idx) noexcept {
        for (uint32_t k = idx + 1u; k < cnt; ++k) arr[k - 1u] = arr[k];
        if (cnt > 0u) --cnt;
    };
    // Shell-preserving iterative column compressor: merges touching interior spans first (keeping outer
    // balloon roof, underside hull, gondola, and grounded foundation 100% intact with zero chunk-half starvation!)
    auto compressColToBudget = [&](BedrockLodLiveSpanV1* arr, uint32_t& cnt, uint32_t budget) noexcept {
        while (cnt > budget && cnt > 1u) {
            // Pass 1: Prefer merging vertically touching spans (0 air gap), favoring enclosed interior layers
            uint32_t bestIdx   = cnt;
            int32_t  bestScore = 0x7FFFFFFF;
            for (uint32_t i = 0u; i + 1u < cnt; ++i) {
                const auto& a = arr[i];
                const auto& b = arr[i + 1u];
                if (a.yBottom != b.yTop + 1) continue;
                const bool wA = isWaterSpan(a);
                const bool wB = isWaterSpan(b);
                if (wA != wB) {
                    // Only absorb touching water into solid if it is above sea level (e.g. interior waterlogged farm slab)
                    const int32_t wTop = wA ? a.yTop : b.yTop;
                    if (wTop <= 64) continue;
                }
                const bool topOfShell = (i == 0u) || (arr[i - 1u].yBottom > a.yTop + 1);
                const bool botOfFloat = (b.yBottom > -56) && ((i + 2u >= cnt) || (b.yBottom > arr[i + 2u].yTop + 1));
                int32_t score = rgbDiff(a.rgb24, b.rgb24);
                if (wA != wB) score += 260;
                if (topOfShell) score += 180;
                if (botOfFloat) score += 160;
                if ((a.flags & BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE) != 0u ||
                    (b.flags & BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE) != 0u) {
                    score += 320;
                }
                if (score < bestScore) { bestScore = score; bestIdx = i; }
            }
            if (bestIdx < cnt) {
                auto& a = arr[bestIdx];
                const auto& b = arr[bestIdx + 1u];
                const bool wA = isWaterSpan(a);
                const bool wB = isWaterSpan(b);
                const bool topOfShell = (bestIdx == 0u) || (arr[bestIdx - 1u].yBottom > a.yTop + 1);
                const bool botOfFloat = (b.yBottom > -56) && ((bestIdx + 2u >= cnt) || (b.yBottom > arr[bestIdx + 2u].yTop + 1));
                const int32_t mergedTop = a.yTop;
                const int32_t mergedBot = b.yBottom;
                // Keep solid over enclosed water; otherwise keep exterior shell color (top or underside) or thicker span
                if (wA && !wB) {
                    a = b;
                } else if (!wA && !wB) {
                    const int32_t hA = a.yTop - a.yBottom + 1;
                    const int32_t hB = b.yTop - b.yBottom + 1;
                    if ((!topOfShell && botOfFloat) || (!topOfShell && !botOfFloat && hB > hA)) {
                        a.rgb24 = b.rgb24;
                        a.flags = b.flags;
                        a.meta7 = b.meta7;
                        a.reserved = b.reserved;
                    }
                    if (b.blockLight4 > a.blockLight4) a.blockLight4 = b.blockLight4;
                }
                a.yTop    = static_cast<int16_t>(mergedTop);
                a.yBottom = static_cast<int16_t>(mergedBot);
                eraseAt(arr, cnt, bestIdx + 1u);
                continue;
            }

            // Pass 2: All remaining spans are air-separated — bridge tiny interior air gaps (<= 3 blocks)
            // before ever dropping an interior sliver, and NEVER drop topmost roof or grounded foundation!
            uint32_t bestGapIdx = cnt;
            int32_t  bestGap    = 0x7FFFFFFF;
            for (uint32_t i = 0u; i + 1u < cnt; ++i) {
                const auto& a = arr[i];
                const auto& b = arr[i + 1u];
                if (isWaterSpan(a) || isWaterSpan(b)) continue;
                const int32_t gap = static_cast<int32_t>(a.yBottom) - static_cast<int32_t>(b.yTop) - 1;
                if (gap >= 1 && gap <= 3 && gap < bestGap) {
                    bestGap = gap;
                    bestGapIdx = i;
                }
            }
            if (bestGapIdx < cnt) {
                auto& a = arr[bestGapIdx];
                const auto& b = arr[bestGapIdx + 1u];
                a.yBottom = b.yBottom;
                if (b.blockLight4 > a.blockLight4) a.blockLight4 = b.blockLight4;
                eraseAt(arr, cnt, bestGapIdx + 1u);
                continue;
            }

            // Pass 3: Drop thinnest interior non-water span (strictly between index 0 and last span)
            uint32_t dropIdx = cnt;
            int32_t  dropScore = 0x7FFFFFFF;
            for (uint32_t i = 1u; i + 1u < cnt; ++i) {
                const auto& s = arr[i];
                if (isWaterSpan(s) && s.yTop <= 64) continue;
                int32_t h = static_cast<int32_t>(s.yTop) - static_cast<int32_t>(s.yBottom) + 1;
                if ((s.flags & BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE) != 0u) h += 64;
                if (h < dropScore) { dropScore = h; dropIdx = i; }
            }
            if (dropIdx < cnt) {
                eraseAt(arr, cnt, dropIdx);
            } else {
                eraseAt(arr, cnt, cnt - 1u);
            }
        }
    };

    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const uint32_t colIdx = static_cast<uint32_t>(z * 16 + x);
            const LiveBiomePalette& bPal = biomeQuarts[((z >> 2) * 4) + (x >> 2)];

            LiveColScratch& col = tlCols[colIdx];
            col.count           = 0u;
            bool     inSpan     = false;
            bool     inWater    = false;
            int32_t  curTop     = -64;
            int32_t  curBot     = -64;
            uint8_t  curFlags   = 0u;
            uint8_t  curBlk     = 0u;
            uint8_t  curMeta7   = 0u;
            uint8_t  curRes     = 0u;
            uint32_t curRgb24   = 0u;

            auto flushSpan = [&]() noexcept {
                if (!inSpan) return;
                inSpan = false;
                if (col.count >= 64u) return;
                const int32_t cTop = std::clamp(curTop, -64, 384);
                const int32_t cBot = std::clamp(curBot, -64, cTop);
                BedrockLodLiveSpanV1 sp{};
                sp.yTop        = static_cast<int16_t>(cTop);
                sp.yBottom     = static_cast<int16_t>(cBot);
                sp.rgb24       = curRgb24;
                sp.flags       = curFlags;
                sp.blockLight4 = curBlk;
                sp.meta7       = inWater
                    ? static_cast<uint8_t>(std::clamp(cTop - cBot + 1, 1, 127))
                    : curMeta7;
                sp.reserved    = inWater ? static_cast<uint8_t>(bPal.waterTintIdx & 0x0Fu) : curRes;
                col.spans[col.count++] = sp;
            };

            for (int32_t wy = yMax; wy >= yMin; --wy) {
                const int32_t si = (wy >> 4) - kMinSub;
                const void* s0 = (si >= 0 && si < kNumSub) ? stor0[si] : nullptr;
                const void* s1 = (si >= 0 && si < kNumSub) ? stor1[si] : nullptr;
                if (s0 == nullptr && s1 == nullptr) {
                    flushSpan();
                    wy = (wy & ~15); // Jump directly to bottom of empty subchunk
                    continue;
                }
                const uint16_t idx = static_cast<uint16_t>((x << 8) | (z << 4) | (wy & 15));
                const void* blk0 = (s0 != nullptr) ? SafeGetElement(s0, idx, st.scsGetElementVidx) : nullptr;
                LiveLodBlockVisual bv = ClassifyBlockForLiveLod(blk0, st);
                if (bv.specialKind == 4u) {
                    return false; // Unreceived client placeholder block encountered mid-chunk -> retry later!
                }

                // Thin emitters (torch/lantern/campfire/end_rod) stamp blockLight4 onto supporting span + 3x3 halo, NEVER directEmissive!
                if (bv.specialKind == 1u || bv.specialKind == 2u) {
                    flushSpan();
                    if (bv.blockLight4 > torchLight[colIdx]) {
                        torchLight[colIdx] = bv.blockLight4;
                        torchCool[colIdx]  = (bv.specialKind == 2u) ? 1u : 0u;
                        torchY[colIdx]     = static_cast<int16_t>(std::clamp(wy, -64, 384));
                    }
                    continue;
                }
                if (bv.specialKind == 3u) {
                    flushSpan();
                    pinkPetals[colIdx] = 1u;
                    continue;
                }
                if (bv.flags == 0u && s1 != nullptr) {
                    const void* blk1 = SafeGetElement(s1, idx, st.scsGetElementVidx);
                    if (blk1 != nullptr && (ClassifyBlockForLiveLod(blk1, st).flags & BEDROCK_LOD_LIVE_COL_FLAG_WATER) != 0u) {
                        bv.flags = BEDROCK_LOD_LIVE_COL_FLAG_WATER;
                    }
                }
                if (bv.flags == 0u) {
                    flushSpan();
                    continue;
                }

                const bool isW = (bv.flags & BEDROCK_LOD_LIVE_COL_FLAG_WATER) != 0u;
                if (isW) {
                    if (inSpan && inWater) {
                        curBot = wy;
                    } else {
                        flushSpan();
                        inSpan   = true;
                        inWater  = true;
                        curTop   = wy;
                        curBot   = wy;
                        curFlags = BEDROCK_LOD_LIVE_COL_FLAG_WATER;
                        curBlk   = 0u;
                        curMeta7 = 1u;
                        curRes   = static_cast<uint8_t>(bPal.waterTintIdx & 0x0Fu);
                        curRgb24 = 0x2D73D2u;
                    }
                    continue;
                }

                // Solid / foliage / emissive block (split spans when material flags or non-tinted RGB shifts so airships never smear downward!)
                const bool sameSolidColor = (bv.tintMode != 0u) ||
                    (std::abs(static_cast<int>(bv.r) - static_cast<int>((curRgb24 >> 16u) & 0xFFu)) +
                     std::abs(static_cast<int>(bv.g) - static_cast<int>((curRgb24 >> 8u)  & 0xFFu)) +
                     std::abs(static_cast<int>(bv.b) - static_cast<int>( curRgb24         & 0xFFu)) <= 48);
                if (inSpan && !inWater && bv.flags == curFlags && sameSolidColor) {
                    curBot = wy;
                    if (bv.blockLight4 > curBlk) curBlk = bv.blockLight4;
                    // Once we hit deep solid bedrock/ground physically below sea level (curBot <= 64, >= 12 contiguous blocks),
                    // anchor foundation to -64 and stop scanning buried caves! NEVER anchor high sky structures (curBot > 64)!
                    if (dimId == 0 && curBot <= 64 && (curTop - curBot + 1) >= 12 &&
                        (curFlags & BEDROCK_LOD_LIVE_COL_FLAG_FOLIAGE) == 0u) {
                        curBot = -64;
                        flushSpan();
                        break;
                    }
                } else {
                    flushSpan();
                    uint8_t sr = bv.r, sg = bv.g, sb = bv.b;
                    if (bv.tintMode != 0u) {
                        ApplyLiveBiomeTint(bPal, bv.tintMode, sr, sg, sb);
                        // Encrypted-pack biome-relative shift is applied live on GPU in BedrockLOD PSLodTerrain (zero cache baking).
                    }
                    inSpan   = true;
                    inWater  = false;
                    curTop   = wy;
                    curBot   = wy;
                    curFlags = bv.flags;
                    curBlk   = bv.blockLight4;
                    curMeta7 = ((bv.flags & BEDROCK_LOD_LIVE_COL_FLAG_GRASS_SIDE) != 0u) ? 2u : 0u;
                    curRes   = 0u;
                    curRgb24 = (static_cast<uint32_t>(sr) << 16u) | (static_cast<uint32_t>(sg) << 8u) | static_cast<uint32_t>(sb);
                }
            }
            flushSpan();

            // Enforce Grounded Foundation Invariant (Overworld dim == 0):
            // 1) Absorb enclosed interior water sandwiched between touching solids strictly above sea level (Y > 64)
            //    so internal waterlogged slabs/farms inside airship hulls don't shatter the hull into 10 spans.
            // 2) For any contiguous solid mass reaching yBottom <= 64, keep at most 2 top surface strata and anchor
            //    the remainder to yBottom = -64 (collapses buried mountain rock/ore strata AND caves!).
            //    Floating sky structures (airships/bridges/canopies separated by air with yBottom > 64) ALWAYS retain exact [yBottom, yTop]!
            if (dimId == 0 && col.count > 0u) {
                for (uint32_t si = 1u; si + 1u < col.count; ) {
                    if (isWaterSpan(col.spans[si]) && col.spans[si].yTop > 64 &&
                        !isWaterSpan(col.spans[si - 1u]) && !isWaterSpan(col.spans[si + 1u]) &&
                        col.spans[si - 1u].yBottom == col.spans[si].yTop + 1 &&
                        col.spans[si].yBottom == col.spans[si + 1u].yTop + 1) {
                        col.spans[si - 1u].yBottom = col.spans[si].yBottom;
                        eraseAt(col.spans, col.count, si);
                        // Also merge si-1 and new si if same flags & close color after absorbing interior water
                        if (si < col.count && col.spans[si - 1u].flags == col.spans[si].flags &&
                            rgbDiff(col.spans[si - 1u].rgb24, col.spans[si].rgb24) <= 48) {
                            col.spans[si - 1u].yBottom = col.spans[si].yBottom;
                            if (col.spans[si].blockLight4 > col.spans[si - 1u].blockLight4) {
                                col.spans[si - 1u].blockLight4 = col.spans[si].blockLight4;
                            }
                            eraseAt(col.spans, col.count, si);
                        }
                    } else {
                        ++si;
                    }
                }

                uint32_t foundationIdx = col.count;
                for (uint32_t si = 0u; si < col.count; ++si) {
                    const auto& sp = col.spans[si];
                    if (!isWaterSpan(sp) && !isFoliageSpan(sp) && sp.yBottom <= 64) {
                        foundationIdx = si;
                        break;
                    }
                }
                if (foundationIdx < col.count) {
                    // Walk upward through contiguous touching solid strata belonging to the same grounded mountain mass
                    uint32_t massStart = foundationIdx;
                    while (massStart > 0u) {
                        const auto& prev = col.spans[massStart - 1u];
                        if (isWaterSpan(prev) || isFoliageSpan(prev)) break;
                        if (prev.yBottom != col.spans[massStart].yTop + 1) break;
                        --massStart;
                    }
                    // Keep at most 2 topmost strata of a grounded mountain/cliff mass (e.g. grass/snow + dirt/stone)
                    // and collapse deeper buried underground rock/granite/diorite/ore strata into the -64 foundation!
                    const uint32_t anchorIdx = std::min<uint32_t>(foundationIdx, massStart + 1u);
                    col.spans[anchorIdx].yBottom = -64;
                    col.count = anchorIdx + 1u;
                }
            }

            if (col.count > 0u) {
                ++validCols;
                const uint32_t softCap = (dimId == 0) ? 10u : 8u;
                if (col.count > softCap) {
                    compressColToBudget(col.spans, col.count, softCap);
                }
            }
        }
    }

    // Two-Pass Water-Filling Fair Chunk Budget Allocator across all 256 columns:
    // Guarantees EVERY column gets at least fairCap >= 6 spans (1536 / 256 = 6) and distributes surplus
    // slots from simple 1-2 span ocean/plains columns to complex multi-deck airship columns (ZERO 1-span starvation!).
    uint32_t totalRawSpans = 0u;
    for (uint32_t c = 0u; c < 256u; ++c) totalRawSpans += tlCols[c].count;

    uint32_t colBudget[256]{};
    if (totalRawSpans <= BEDROCK_LOD_LIVE_MAX_SPANS) {
        for (uint32_t c = 0u; c < 256u; ++c) colBudget[c] = tlCols[c].count;
    } else {
        uint32_t fairCap = 1u;
        for (uint32_t tryCap = 10u; tryCap >= 1u; --tryCap) {
            uint32_t sum = 0u;
            for (uint32_t c = 0u; c < 256u; ++c) sum += std::min<uint32_t>(tlCols[c].count, tryCap);
            if (sum <= BEDROCK_LOD_LIVE_MAX_SPANS) {
                fairCap = tryCap;
                break;
            }
        }
        uint32_t used = 0u;
        for (uint32_t c = 0u; c < 256u; ++c) {
            colBudget[c] = std::min<uint32_t>(tlCols[c].count, fairCap);
            used += colBudget[c];
        }
        uint32_t surplus = (used < BEDROCK_LOD_LIVE_MAX_SPANS) ? (BEDROCK_LOD_LIVE_MAX_SPANS - used) : 0u;
        for (uint32_t c = 0u; c < 256u && surplus > 0u; ++c) {
            if (tlCols[c].count > colBudget[c]) {
                ++colBudget[c];
                --surplus;
            }
        }
    }

    for (uint32_t colIdx = 0u; colIdx < 256u; ++colIdx) {
        outSnap.colOffsets[colIdx] = static_cast<uint16_t>(outSnap.spanCount);
        LiveColScratch& col = tlCols[colIdx];
        if (col.count > colBudget[colIdx]) {
            compressColToBudget(col.spans, col.count, colBudget[colIdx]);
        }
        for (uint32_t si = 0u; si < col.count && outSnap.spanCount < BEDROCK_LOD_LIVE_MAX_SPANS; ++si) {
            outSnap.spans[outSnap.spanCount++] = col.spans[si];
        }
    }
    outSnap.colOffsets[256] = static_cast<uint16_t>(outSnap.spanCount);

    // Require at least half the 16x16 chunk to have valid non-placeholder terrain/water before publishing
    if (validCols < 128u || outSnap.spanCount == 0u) return false;

    // Stamp thin emitters (14..15) onto their exact supporting solid column (3x3 halo bandaid pruned; BedrockLOD BFS owns spread!)
    uint8_t haloL[256]{};
    uint8_t haloC[256]{};
    int16_t haloY[256]{};
    for (uint32_t c = 0u; c < 256u; ++c) {
        if (torchLight[c] > 0u) { haloL[c] = torchLight[c]; haloC[c] = torchCool[c]; haloY[c] = torchY[c]; }
    }
    for (uint32_t c = 0u; c < 256u; ++c) {
        const uint16_t beg = outSnap.colOffsets[c];
        const uint16_t end = outSnap.colOffsets[c + 1u];
        if (beg >= end) continue;
        if (pinkPetals[c] != 0u) {
            for (uint16_t si = beg; si < end; ++si) {
                auto& sp = outSnap.spans[si];
                if ((sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_SOLID) == 0u) continue;
                uint8_t r = static_cast<uint8_t>((sp.rgb24 >> 16u) & 0xFFu);
                uint8_t g = static_cast<uint8_t>((sp.rgb24 >> 8u)  & 0xFFu);
                uint8_t b = static_cast<uint8_t>( sp.rgb24         & 0xFFu);
                r = static_cast<uint8_t>((int(r) * 35 + 244 * 65) / 100);
                g = static_cast<uint8_t>((int(g) * 35 + 167 * 65) / 100);
                b = static_cast<uint8_t>((int(b) * 35 + 193 * 65) / 100);
                sp.rgb24 = (static_cast<uint32_t>(r) << 16u) | (static_cast<uint32_t>(g) << 8u) | static_cast<uint32_t>(b);
                break;
            }
        }
        if (haloL[c] > 0u) {
            // Prefer the solid span directly supporting the torch/lantern Y; fall back to topmost solid span
            uint16_t targetIdx = end;
            int32_t  bestDist  = 9999;
            for (uint16_t si = beg; si < end; ++si) {
                const auto& sp = outSnap.spans[si];
                if ((sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_SOLID) == 0u) continue;
                const int32_t d = std::abs(static_cast<int32_t>(haloY[c]) - static_cast<int32_t>(sp.yTop) - 1);
                if (d < bestDist) { bestDist = d; targetIdx = si; }
            }
            if (targetIdx < end && haloL[c] > outSnap.spans[targetIdx].blockLight4) {
                outSnap.spans[targetIdx].blockLight4 = haloL[c];
                if (haloC[c] != 0u) outSnap.spans[targetIdx].flags |= BEDROCK_LOD_LIVE_COL_FLAG_COOL_LIGHT;
                else                outSnap.spans[targetIdx].flags &= ~BEDROCK_LOD_LIVE_COL_FLAG_COOL_LIGHT;
            }
        }
    }
    return true;
}

} // namespace

std::string StandaloneChunkStreamer::SampleBiomeName(const float camPos[3]) noexcept {
    if (mDisabledByEnv.load(std::memory_order_relaxed) || camPos == nullptr) return {};
    if (!std::isfinite(camPos[0]) || !std::isfinite(camPos[1]) || !std::isfinite(camPos[2])) return {};
    // w49: Prefer Dimension::mChunkSource (full world) over RenderChunkBuilder::mLocalSource (tiny worker window)
    void* chunkSrc = g_ActiveDimChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_FallbackChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) chunkSrc = g_LatestChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) return {};

    const int32_t bx = static_cast<int32_t>(std::floor(std::clamp(camPos[0], -30000000.0f, 30000000.0f)));
    const int32_t by = static_cast<int32_t>(std::floor(std::clamp(camPos[1], -512.0f, 4096.0f)));
    const int32_t bz = static_cast<int32_t>(std::floor(std::clamp(camPos[2], -30000000.0f, 30000000.0f)));
    std::shared_ptr<void> lc = SafeGetExistingChunk(chunkSrc, bx >> 4, bz >> 4, mStructs.csGetExistingChunkVidx);
    if (!lc) return {};

    char nameBuf[64]{};
    size_t nameLen = 0u;
    const int32_t clampedNethY = std::clamp(by, 8, 118);
    const int32_t tryYs[4] = { by, clampedNethY, 64, 36 };
    for (int yi = 0; yi < 4; ++yi) {
        if (TryReadBiomeNameFromChunk(lc.get(), bx, tryYs[yi], bz, mStructs, nameBuf, sizeof(nameBuf), nameLen) && nameLen > 0u) {
            return std::string(nameBuf, nameLen);
        }
    }
    return {};
}

void StandaloneChunkStreamer::Tick(const float camPos[3]) noexcept {
    static std::atomic<bool> sEvictCbRegistered{ false };
    if (!sEvictCbRegistered.exchange(true, std::memory_order_acq_rel)) {
        dxr::AccelerationStructureManager::SetSubchunkEvictedCallback(&OnSubchunkEvictedFromGpu);
    }
    if (mDisabledByEnv.load(std::memory_order_relaxed) || mBridge == nullptr || camPos == nullptr || vibrantpt::core::IsBypassToVibrantVisuals()) {
        return;
    }
    if (!std::isfinite(camPos[0]) || !std::isfinite(camPos[1]) || !std::isfinite(camPos[2])) {
        return;
    }
    // w49: Always prefer Dimension::mChunkSource (full dimension) so distant valley chunks stream lights without placing a block
    void* chunkSrc = g_FallbackChunkSource.load(std::memory_order_acquire);
    if (chunkSrc == nullptr) {
        chunkSrc = g_LatestChunkSource.load(std::memory_order_acquire);
    }
    if (chunkSrc == nullptr) {
        ++mZeroTickCount;
        if (mZeroTickCount >= 10u && !mLoggedDiag && mLogFn != nullptr) {
            mLoggedDiag = true;
            char dbuf[192]{};
            std::snprintf(
                dbuf, sizeof(dbuf),
                "[STANDALONE_CHUNKS_DIAG] chunkSrc=0000000000000000 dirty=0 buildHits=%u lastErr=-1",
                g_BuildHits.load(std::memory_order_relaxed)
            );
            mLogFn(dbuf);
        }
        return;
    }

    LARGE_INTEGER t0{};
    QueryPerformanceCounter(&t0);

    const float clampedX = std::clamp(camPos[0], -30000000.0f, 30000000.0f);
    const float clampedY = std::clamp(camPos[1], -512.0f, 4096.0f);
    const float clampedZ = std::clamp(camPos[2], -30000000.0f, 30000000.0f);
    const int32_t camCx = static_cast<int32_t>(std::floor(clampedX / 16.0f));
    const int32_t camCy = static_cast<int32_t>(std::floor(clampedY / 16.0f));
    const int32_t camCz = static_cast<int32_t>(std::floor(clampedZ / 16.0f));
    g_CamSubX.store(camCx, std::memory_order_relaxed);
    g_CamSubY.store(camCy, std::memory_order_relaxed);
    g_CamSubZ.store(camCz, std::memory_order_relaxed);
    g_CamBlkX.store(static_cast<int32_t>(std::floor(clampedX)), std::memory_order_relaxed);
    g_CamBlkZ.store(static_cast<int32_t>(std::floor(clampedZ)), std::memory_order_relaxed);

    // Fix 1 (cutout pack epoch sync): If BedrockInjector finishes loading user resource packs AFTER initial
    // subchunks were meshed (epoch 1 -> 2), re-enqueue nearby built subchunks once so untouched cutout blocks
    // (copper trapdoors, doors, grates, foliage) adopt the refreshed pack's cutout mask IDs in lockstep with t17.
    if (const BedrockHostApiV2* hostV2 = QueryHostApiV2Streamer();
        hostV2 != nullptr && hostV2->GetBlockVisualEpoch != nullptr) {
        const uint32_t curPackEp = hostV2->GetBlockVisualEpoch();
        if (curPackEp != 0u && curPackEp != mLastPackVisualEpoch) {
            const uint32_t prevPackEp = mLastPackVisualEpoch;
            mLastPackVisualEpoch = curPackEp;
            if (prevPackEp != 0u && mStreamedCount.load(std::memory_order_relaxed) > 0u) {
                g_BlockCacheEpoch.fetch_add(1ull, std::memory_order_acq_rel);
                size_t requeued = 0u;
                {
                    std::lock_guard<std::mutex> lk(g_QueueMutex);
                    std::vector<SubchunkKey> toRefresh;
                    toRefresh.reserve(256u);
                    for (const auto& sk : g_BuiltSet) {
                        if (std::abs(sk.cx - camCx) <= 6 && std::abs(sk.cz - camCz) <= 6) {
                            toRefresh.push_back(sk);
                        }
                    }
                    for (const auto& sk : toRefresh) {
                        g_BuiltSet.erase(sk);
                        g_EmptyBuildCounts.erase(sk);
                        g_EmptyRetryFrame.erase(sk);
                        g_SettledEmptySet.erase(sk);
                        if (g_QueuedSet.find(sk) == g_QueuedSet.end() && g_DirtyQueue.size() < 8192u) {
                            g_QueuedSet.insert(sk);
                            g_DirtyQueue.push_front(sk);
                            ++requeued;
                        }
                    }
                }
                if (mLogFn != nullptr && requeued > 0u) {
                    char pbuf[192]{};
                    std::snprintf(
                        pbuf, sizeof(pbuf),
                        "[STANDALONE_CHUNKS] Pack visual epoch %u -> %u: re-queued %zu nearby subchunks for cutout refresh",
                        prevPackEp, curPackEp, requeued
                    );
                    mLogFn(pbuf);
                }
            }
        }
    }

    // Phase 5C: When Simple-Mode GPU Terrain Frontend is toggled ON mid-world, re-queue already-built
    // nearby subchunks so GpuDrivenTerrain populates immediately without requiring a world reload.
    {
        static bool sWasSimpleFeEnabled = false;
        const bool curSimpleFe = core::SettingsStore::Instance().Snapshot().enableSimpleFrontend;
        if (curSimpleFe && !sWasSimpleFeEnabled) {
            size_t requeuedSf = 0u;
            {
                std::lock_guard<std::mutex> qlk(g_QueueMutex);
                std::vector<SubchunkKey> toFeed;
                toFeed.reserve(g_BuiltSet.size());
                for (const auto& sk : g_BuiltSet) {
                    if (std::abs(sk.cx - camCx) <= 12 && std::abs(sk.cz - camCz) <= 12) {
                        toFeed.push_back(sk);
                    }
                }
                for (const auto& sk : toFeed) {
                    g_BuiltSet.erase(sk);
                    if (g_QueuedSet.find(sk) == g_QueuedSet.end() && g_DirtyQueue.size() < 8192u) {
                        g_QueuedSet.insert(sk);
                        g_DirtyQueue.push_front(sk);
                        ++requeuedSf;
                    }
                }
            }
            if (mLogFn != nullptr && requeuedSf > 0u) {
                char sfb[192]{};
                std::snprintf(
                    sfb, sizeof(sfb),
                    "[STANDALONE_CHUNKS] Simple Frontend enabled mid-world: re-queued %zu nearby subchunks into GpuDrivenTerrain",
                    requeuedSf
                );
                mLogFn(sfb);
            }
        }
        sWasSimpleFeEnabled = curSimpleFe;
    }

    // w39/w73: Reset stale subchunks from prior world/dimension immediately on menu exit, chunkSource change, or long teleport.
    const uint64_t hookResetEpoch = mBridge->WorldResetEpoch();
    const bool     epochReset     = (hookResetEpoch != mLastWorldResetEpoch);
    if (epochReset) {
        mLastWorldResetEpoch = hookResetEpoch;
    }
    const bool bigJump = g_HasSeededOnce &&
        (std::llabs(static_cast<int64_t>(camCx) - static_cast<int64_t>(mLastSeedCx)) > 16 ||
         std::llabs(static_cast<int64_t>(camCz) - static_cast<int64_t>(mLastSeedCz)) > 16);
    const bool streamerReset = g_WorldResetPending.exchange(false, std::memory_order_acq_rel) || bigJump;
    if (epochReset || streamerReset) {
        std::vector<SubchunkKey> stale;
        {
            std::lock_guard<std::mutex> lk(g_QueueMutex);
            stale.reserve(g_BuiltSet.size());
            for (const auto& sk : g_BuiltSet) stale.push_back(sk);
            g_DirtyQueue.clear();
            g_QueuedSet.clear();
            g_BuiltSet.clear();
            g_EmptyBuildCounts.clear();
            g_EmptyRetryFrame.clear();
            g_SettledEmptySet.clear();
            g_BlockEditKeys.clear();
            g_NearResetRetriedSet.clear();
            g_NearResetRetryQueue.clear();
            g_TicksSinceWorldReset = 0u;
            g_DetectedNativeChunks.store(8.0f, std::memory_order_relaxed);
            g_BuildWindowMaxChunks.store(0.0f, std::memory_order_relaxed);
            g_NatDistProbeTicks = 0u;
            interop::InteropHost::Instance().SetDetectedNativeDistBlocks(128.0f);
        }
        {
            std::lock_guard<std::mutex> llk(g_LiveLodMutex);
            g_LiveLodQueue.clear();
            g_LiveLodQueuedSet.clear();
            g_LiveLodUrgentSet.clear();
            g_LiveLodSubchunkMask.clear();
        }
        g_MeshWorkerEpoch.fetch_add(1ull, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> jlk(g_MeshJobMutex);
            g_MeshJobs.clear();
        }
        g_BlockCacheEpoch.fetch_add(1ull, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
            g_VoxelSliceCache.clear();
            g_BuiltStorPtr.clear();
            ResetVoxelOwnershipTableLocked();
        }
        dxr::RenderDragonUnpackPass::ClearVoxelBlockIdVolume();
        for (const auto& sk : stale) {
            mBridge->RemoveSubchunk(sk.cx, sk.cy, sk.cz);
        }
        if (streamerReset && !epochReset) {
            mBridge->ResetWorldRenderState(bigJump ? "teleport_jump" : "dimension_or_world_change");
            mLastWorldResetEpoch = mBridge->WorldResetEpoch();
        }
        g_HasSeededOnce = false;
        g_LastSeedCy    = 0x7FFFFFFF;
        mStreamedCount.store(0u, std::memory_order_relaxed);
        g_EditDiagLogs.store(0u, std::memory_order_relaxed);
        if (mLogFn != nullptr && !stale.empty()) {
            char rbuf[160]{};
            std::snprintf(rbuf, sizeof(rbuf), "[STANDALONE_CHUNKS] World/dimension reset: evicted %zu stale subchunks", stale.size());
            mLogFn(rbuf);
        }
    }

    ++g_TicksSinceWorldReset;
    const auto rtCfg = core::SettingsStore::Instance().Snapshot();
    const bool isLowPower = (core::SettingsStore::Instance().Telemetry().presentMs >= 80.0);
    const bool isLowVramTier = rtCfg.simulate4GbVram || (interop::InteropHost::Instance().VramTier() != 0u);
    const int detectedNativeRad = std::clamp(
        static_cast<int>(std::ceil(g_DetectedNativeChunks.load(std::memory_order_relaxed))) + 1,
        12,
        18
    );
    const int kRad = (rtCfg.rtChunkDistance > 0)
        ? std::clamp(rtCfg.rtChunkDistance, 8, 32)
        : (rtCfg.enableSimpleFrontend ? (isLowVramTier ? 10 : detectedNativeRad) : (isLowVramTier ? 9 : 11));
    const int kEvictRad = kRad + 2;
    const int kSwapRad  = std::min(kRad, 10);
    static int sPrevRtRad = -1;
    const bool radChanged = (sPrevRtRad != kRad);
    if (radChanged) sPrevRtRad = kRad;
    static uint32_t sReseedTickCounter = 0u;
    const bool movedChunk = (radChanged || !g_HasSeededOnce || camCx != mLastSeedCx || camCy != g_LastSeedCy || camCz != mLastSeedCz);
    const bool stationary = (!movedChunk && g_HasSeededOnce);

    // Live R_native tracking: probe 4 cardinal ChunkSource rays every ~0.5s while moving, or ~3.0s while stationary (P1.3)
    const uint32_t natProbeInterval = isLowPower ? 300u : (stationary ? 180u : 30u);
    if (chunkSrc != nullptr && (++g_NatDistProbeTicks >= natProbeInterval || g_TicksSinceWorldReset == 5u)) {
        g_NatDistProbeTicks = 0u;
        auto probeRay = [&](int ddx, int ddz) noexcept -> int {
            int furthest = 0;
            for (int r = 6; r <= 64; r += 4) {
                if (SafeGetExistingChunk(chunkSrc, camCx + ddx * r, camCz + ddz * r, mStructs.csGetExistingChunkVidx)) {
                    furthest = r;
                } else if (furthest > 0) {
                    break;
                }
            }
            if (furthest > 0) {
                for (int r = furthest + 1; r <= std::min(furthest + 3, 64); ++r) {
                    if (SafeGetExistingChunk(chunkSrc, camCx + ddx * r, camCz + ddz * r, mStructs.csGetExistingChunkVidx)) {
                        furthest = r;
                    } else {
                        break;
                    }
                }
            }
            return furthest;
        };
        int rays[4] = {
            probeRay(1, 0), probeRay(-1, 0),
            probeRay(0, 1), probeRay(0, -1)
        };
        int validRays[4]{};
        int validCount = 0;
        for (int ri = 0; ri < 4; ++ri) {
            if (rays[ri] >= 5) validRays[validCount++] = rays[ri];
        }
        int pickedRay = 0;
        int baseRay   = 0;
        if (validCount > 0) {
            std::sort(validRays, validRays + validCount);
            // Use minimum (or 2nd-smallest if 1 cardinal ray hits an unexplored void/border)
            // so lazily unloaded trailing chunks behind the player during flight never inflate rNat!
            pickedRay = (validCount >= 3 && validRays[0] < 6) ? validRays[1] : validRays[0];
            // Fallback when no RenderChunkBuilder::build peak is known yet: subtract 2ch for unmeshed border
            baseRay = std::max(6, pickedRay - 2);
        }
        const float buildPeak = g_BuildWindowMaxChunks.exchange(0.0f, std::memory_order_relaxed);
        static float    sRecentBuildPeak = 0.0f;
        static uint64_t sBuildPeakEpoch  = 0ull;
        if (sBuildPeakEpoch != mLastWorldResetEpoch) {
            sBuildPeakEpoch  = mLastWorldResetEpoch;
            sRecentBuildPeak = 0.0f;
        }
        if (buildPeak >= 6.0f) {
            if (sRecentBuildPeak < 6.0f || buildPeak > sRecentBuildPeak) {
                sRecentBuildPeak = buildPeak;
            } else {
                sRecentBuildPeak = sRecentBuildPeak * 0.85f + buildPeak * 0.15f;
            }
        }
        if (pickedRay >= 6 && sRecentBuildPeak > static_cast<float>(pickedRay)) {
            sRecentBuildPeak = static_cast<float>(pickedRay);
        }
        // Prefer actual RenderChunkBuilder::build peak (capped by pickedRay, NOT pickedRay - 3!)
        // so 8 RD reports ~8-9ch while 16 RD / 26 RD report their true 16ch / 26ch without freezing at 13ch!
        float obs = static_cast<float>(baseRay);
        if (sRecentBuildPeak >= 6.0f) {
            obs = (pickedRay >= 6)
                ? std::clamp(sRecentBuildPeak, 6.0f, static_cast<float>(pickedRay))
                : std::clamp(sRecentBuildPeak, 6.0f, 64.0f);
        }
        if (obs >= 6.0f && obs <= 64.0f) {
            const float prev = g_DetectedNativeChunks.load(std::memory_order_relaxed);
            const float next = (obs > prev)
                ? (prev * 0.72f + obs * 0.28f)
                : (prev * 0.80f + obs * 0.20f);
            const float clamped = std::clamp(next, 6.0f, 64.0f);
            g_DetectedNativeChunks.store(clamped, std::memory_order_relaxed);
            interop::InteropHost::Instance().SetDetectedNativeDistBlocks(clamped * 16.0f);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_QueueMutex);
        ++g_EmptyRetryTick;
        while (!g_NearResetRetryQueue.empty() && g_NearResetRetryQueue.front().dueTick <= g_TicksSinceWorldReset) {
            const SubchunkKey rk = g_NearResetRetryQueue.front().key;
            g_NearResetRetryQueue.pop_front();
            if (std::abs(rk.cx - camCx) > kRad || std::abs(rk.cz - camCz) > kRad) continue;
            if (g_BuiltSet.find(rk) == g_BuiltSet.end() && g_QueuedSet.find(rk) == g_QueuedSet.end() &&
                g_DirtyQueue.size() < 8192u) {
                g_EmptyRetryFrame.erase(rk);
                g_QueuedSet.insert(rk);
                g_DirtyQueue.push_front(rk);
            }
        }
    }

    bool periodicRetry = false;
    const uint32_t retryInterval = isLowPower ? 600u : (rtCfg.enableSimpleFrontend ? 45u : 180u);
    if (!movedChunk && (++sReseedTickCounter >= retryInterval)) {
        sReseedTickCounter = 0u;
        std::lock_guard<std::mutex> lk(g_QueueMutex);
        periodicRetry = (g_DirtyQueue.size() < 64u);
    }
    if (movedChunk || periodicRetry) {
        if (movedChunk) {
            sReseedTickCounter = 0u;
            g_HasSeededOnce = true;
            mLastSeedCx     = camCx;
            g_LastSeedCy    = camCy;
            mLastSeedCz     = camCz;
            std::vector<SubchunkKey> farEvict;
            {
                std::lock_guard<std::mutex> lk(g_QueueMutex);
                for (auto it = g_BuiltSet.begin(); it != g_BuiltSet.end(); ) {
                    if (std::llabs(static_cast<int64_t>(it->cx) - static_cast<int64_t>(camCx)) > kEvictRad ||
                        std::llabs(static_cast<int64_t>(it->cz) - static_cast<int64_t>(camCz)) > kEvictRad) {
                        farEvict.push_back(*it); g_EmptyBuildCounts.erase(*it); g_EmptyRetryFrame.erase(*it);
                        it = g_BuiltSet.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
                for (const auto& sk : farEvict) {
                    g_VoxelSliceCache.erase(sk);
                    g_BuiltStorPtr.erase(sk);
                }
            }
            for (const auto& sk : farEvict) {
                mBridge->RemoveSubchunk(sk.cx, sk.cy, sk.cz);
            }
            // w56: O(1) slot-owner check over local +/-7 (only hashes on actual toroidal slot miss, zero full-cache scan!)
            {
                std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
                for (int vx = -7; vx <= 7; ++vx) {
                    const int32_t cx = camCx + vx;
                    const uint32_t sx = static_cast<uint32_t>(cx) & 15u;
                    for (int vz = -7; vz <= 7; ++vz) {
                        const int32_t cz = camCz + vz;
                        const uint32_t sz = static_cast<uint32_t>(cz) & 15u;
                        for (int vy = -3; vy <= 3; ++vy) {
                            const int32_t cy = camCy + vy;
                            if (cy < -4 || cy > 19) continue;
                            const auto& own = g_VoxelSlotOwners[sx][static_cast<uint32_t>(cy) & 15u][sz];
                            if (own.cx == cx && own.cy == cy && own.cz == cz) continue;
                            auto vit = g_VoxelSliceCache.find(SubchunkKey{ cx, cy, cz });
                            if (vit != g_VoxelSliceCache.end()) {
                                TrySubmitLocalVoxelSliceLocked(vit->first, vit->second.data, false);
                            }
                        }
                    }
                }
            }
            // A2: Evict distant sent live-LOD entries and enqueue nearest spiral for live client RAM capture (Realms + local)
            g_LiveLodCamCx.store(camCx, std::memory_order_relaxed);
            g_LiveLodCamCz.store(camCz, std::memory_order_relaxed);
            if (interop::InteropHost::Instance().WantsLiveChunkSnapshots()) {
                {
                    std::lock_guard<std::mutex> llk(g_LiveLodMutex);
                    for (auto it = g_LiveLodSubchunkMask.begin(); it != g_LiveLodSubchunkMask.end(); ) {
                        if (std::llabs(static_cast<int64_t>(it->first.cx) - static_cast<int64_t>(camCx)) > 20 ||
                            std::llabs(static_cast<int64_t>(it->first.cz) - static_cast<int64_t>(camCz)) > 20) {
                            it = g_LiveLodSubchunkMask.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                const int lodSpiralR = std::clamp(
                    static_cast<int>(std::ceil(g_DetectedNativeChunks.load(std::memory_order_relaxed))),
                    6, 12
                );
                for (int r = 0; r <= lodSpiralR; ++r) {
                    for (int dx = -r; dx <= r; ++dx) {
                        for (int dz = -r; dz <= r; ++dz) {
                            if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                            EnqueueLiveLodChunk(camCx + dx, camCz + dz, false);
                        }
                    }
                }
            }
        }
        if (periodicRetry) {
            static int32_t  sLastRetryCamCx       = 0x7FFFFFFF;
            static int32_t  sLastRetryCamCz       = 0x7FFFFFFF;
            static uint32_t sStationaryRetryTicks = 0u;
            const bool retryCamMoved = (camCx != sLastRetryCamCx || camCz != sLastRetryCamCz);
            sLastRetryCamCx = camCx;
            sLastRetryCamCz = camCz;
            sStationaryRetryTicks = retryCamMoved ? 0u : (sStationaryRetryTicks + 1u);
            const bool runPeriodicSweeps = retryCamMoved || (sStationaryRetryTicks <= 16u) || ((sStationaryRetryTicks & 7u) == 0u);
            if (runPeriodicSweeps) {
                LARGE_INTEGER swT0{}, swNow{};
                QueryPerformanceCounter(&swT0);
                auto sweepOverBudget = [&]() noexcept -> bool {
                    if (mQpcToMs <= 0.0) return false;
                    QueryPerformanceCounter(&swNow);
                    return (static_cast<double>(swNow.QuadPart - swT0.QuadPart) * mQpcToMs) >= 0.40;
                };
                // w56: Lightweight 1/8-striped r<=10 storage-swap sweep (budget-capped <= 0.40ms)
                static uint32_t sSwapStripe = 0u;
                const uint32_t stripe = (sSwapStripe++) & 7u;
                int32_t dummyMinY = -64;
                for (int dx = -kSwapRad; dx <= kSwapRad && !sweepOverBudget(); ++dx) {
                    if ((static_cast<uint32_t>(dx + 16) & 7u) != stripe) continue;
                    for (int dz = -kSwapRad; dz <= kSwapRad; ++dz) {
                        if (sweepOverBudget()) break;
                        std::shared_ptr<void> lcChk = SafeGetExistingChunk(chunkSrc, camCx + dx, camCz + dz, mStructs.csGetExistingChunkVidx);
                        if (!lcChk) continue;
                        const int32_t swMinSy = std::max(-4, std::min(camCy - 5, 2));
                        const int32_t swMaxSy = std::min(19, camCy + 3);
                        for (int32_t sy = swMinSy; sy <= swMaxSy; ++sy) {
                            const SubchunkKey ck{ camCx + dx, sy, camCz + dz };
                            const void* prevStor = nullptr;
                            {
                                std::lock_guard<std::mutex> vlk(g_VoxelCacheMutex);
                                auto sit = g_BuiltStorPtr.find(ck);
                                if (sit == g_BuiltStorPtr.end()) continue;
                                prevStor = sit->second;
                            }
                            const void* liveStor = ResolveSubChunkStorage(lcChk.get(), sy, mStructs, dummyMinY, 0u);
                            if (liveStor != nullptr && liveStor != prevStor) {
                                EnqueueSubchunk(ck.cx, ck.cy, ck.cz, true);
                            }
                        }
                    }
                }
                // Live-LOD Subchunk-Mask Refresh Sweep (1/16-striped across r<=12, budget-capped <= 0.40ms):
                // Checks existingMask first so already-captured subchunks perform 0 SEH probes while still catching
                // newly arrived Realms upper sky subchunks (airships / towers) without stationary CPU burn.
                if (interop::InteropHost::Instance().WantsLiveChunkSnapshots() && !sweepOverBudget()) {
                    static uint32_t sLodSweepStripe = 0u;
                    const uint32_t lodStripe = (sLodSweepStripe++) & 15u;
                    const int lodSweepR = std::clamp(
                        static_cast<int>(std::ceil(g_DetectedNativeChunks.load(std::memory_order_relaxed))),
                        6, 12
                    );
                    for (int dx = -lodSweepR; dx <= lodSweepR && !sweepOverBudget(); ++dx) {
                        if ((static_cast<uint32_t>(dx + 32) & 15u) != lodStripe) continue;
                        for (int dz = -lodSweepR; dz <= lodSweepR; ++dz) {
                            if (sweepOverBudget()) break;
                            const int32_t cx = camCx + dx;
                            const int32_t cz = camCz + dz;
                            uint32_t existingMask = 0u;
                            {
                                std::lock_guard<std::mutex> llk(g_LiveLodMutex);
                                auto it = g_LiveLodSubchunkMask.find(Chunk2DKey{ cx, cz });
                                if (it != g_LiveLodSubchunkMask.end()) {
                                    existingMask = it->second;
                                }
                            }
                            if ((existingMask & 0x00FFFFFFu) == 0x00FFFFFFu) continue;
                            std::shared_ptr<void> lcLod = SafeGetExistingChunk(chunkSrc, cx, cz, mStructs.csGetExistingChunkVidx);
                            if (!lcLod) continue;
                            uint32_t newBits = 0u;
                            int32_t  hintCy  = -999;
                            for (int32_t sy = 19; sy >= -4; --sy) {
                                const uint32_t bit = 1u << static_cast<uint32_t>(sy + 4);
                                if ((existingMask & bit) != 0u) continue;
                                if (ResolveSubChunkStorage(lcLod.get(), sy, mStructs, dummyMinY, 0u) != nullptr ||
                                    ResolveSubChunkStorage(lcLod.get(), sy, mStructs, dummyMinY, 1u) != nullptr) {
                                    newBits |= bit;
                                    if (hintCy == -999) hintCy = sy;
                                }
                            }
                            if (newBits != 0u) {
                                EnqueueLiveLodChunk(cx, cz, false, hintCy);
                            }
                        }
                    }
                }
            }
        }
        if (movedChunk || periodicRetry) {
            const int32_t minSy = std::max(-4, std::min(camCy - 6, 2));
            const int32_t maxSy = std::min(19, camCy + 4);
            std::lock_guard<std::mutex> lk(g_QueueMutex);
            // Clear stale empty/retry blacklists BEFORE spiral enqueue so newly arrived subchunks mesh immediately
            if (movedChunk) {
                for (auto it = g_SettledEmptySet.begin(); it != g_SettledEmptySet.end(); ) {
                    if (std::abs(it->cx - camCx) <= kRad && std::abs(it->cz - camCz) <= kRad) it = g_SettledEmptySet.erase(it);
                    else ++it;
                }
                for (auto it = g_EmptyBuildCounts.begin(); it != g_EmptyBuildCounts.end(); ) {
                    if (std::abs(it->first.cx - camCx) <= kRad && std::abs(it->first.cz - camCz) <= kRad) it = g_EmptyBuildCounts.erase(it);
                    else ++it;
                }
                for (auto it = g_EmptyRetryFrame.begin(); it != g_EmptyRetryFrame.end(); ) {
                    if (g_EmptyRetryTick >= it->second || (std::abs(it->first.cx - camCx) <= 4 && std::abs(it->first.cz - camCz) <= 4)) {
                        it = g_EmptyRetryFrame.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            auto canQueue = [&](const SubchunkKey& sk) noexcept -> bool {
                if (g_BuiltSet.find(sk) != g_BuiltSet.end() || g_QueuedSet.find(sk) != g_QueuedSet.end() ||
                    g_SettledEmptySet.find(sk) != g_SettledEmptySet.end()) return false;
                auto eit = g_EmptyBuildCounts.find(sk);
                if (eit != g_EmptyBuildCounts.end() && eit->second >= 4u) return false;
                auto rit = g_EmptyRetryFrame.find(sk);
                if (rit != g_EmptyRetryFrame.end() && g_EmptyRetryTick < rit->second) return false;
                return g_DirtyQueue.size() < 8192u;
            };
            for (int r = 2; r >= 0; --r) {
                for (int dx = -r; dx <= r; ++dx) {
                    for (int dz = -r; dz <= r; ++dz) {
                        if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                        for (int dy = -5; dy <= 2; ++dy) {
                            const int32_t sy = camCy + dy;
                            if (sy < -8 || sy > 24) continue;
                            const SubchunkKey k{ camCx + dx, sy, camCz + dz };
                            if (canQueue(k)) {
                                g_QueuedSet.insert(k);
                                g_DirtyQueue.push_front(k);
                            }
                        }
                        // w85: Ensure bedrock-floor subchunks (Y=-64..-1, e.g. beacons buried at Y=-58) stream right below player
                        for (int32_t sy = -4; sy <= -1; ++sy) {
                            const SubchunkKey k{ camCx + dx, sy, camCz + dz };
                            if (canQueue(k)) {
                                g_QueuedSet.insert(k);
                                g_DirtyQueue.push_back(k);
                            }
                        }
                    }
                }
            }
            for (int r = 0; r <= kRad; ++r) {
                for (int dx = -r; dx <= r; ++dx) {
                    for (int dz = -r; dz <= r; ++dz) {
                        if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                        for (int32_t sy = minSy; sy <= maxSy; ++sy) {
                            const SubchunkKey k{ camCx + dx, sy, camCz + dz };
                            if (canQueue(k)) {
                                g_QueuedSet.insert(k);
                                g_DirtyQueue.push_back(k);
                            }
                        }
                    }
                }
            }
            if (movedChunk) {
                // Prioritize approaching subchunks closest to the camera ahead of stale behind-camera queue entries
                if (g_DirtyQueue.size() > 32u) {
                    std::sort(g_DirtyQueue.begin(), g_DirtyQueue.end(), [&](const SubchunkKey& a, const SubchunkKey& b) noexcept {
                        const bool ea = (g_BlockEditKeys.find(a) != g_BlockEditKeys.end());
                        const bool eb = (g_BlockEditKeys.find(b) != g_BlockEditKeys.end());
                        if (ea != eb) return ea;
                        const int64_t da = static_cast<int64_t>(a.cx - camCx) * (a.cx - camCx) + static_cast<int64_t>(a.cz - camCz) * (a.cz - camCz);
                        const int64_t db = static_cast<int64_t>(b.cx - camCx) * (b.cx - camCx) + static_cast<int64_t>(b.cz - camCz) * (b.cz - camCz);
                        return da < db;
                    });
                }
            }
        }
    }

    LARGE_INTEGER tDisp0{};
    QueryPerformanceCounter(&tDisp0);

    // v2 Phase 1A: Render-thread Tick() ONLY acquires ref-counted LevelChunk handles and dispatches
    // PendingMeshJobs to the BELOW_NORMAL background worker thread, keeping render-thread Tick() <= 0.25 ms!
    size_t inFlightJobs = 0u;
    {
        std::lock_guard<std::mutex> jlk(g_MeshJobMutex);
        inFlightJobs = g_MeshJobs.size();
    }
    const uint64_t curWorkerEp = g_MeshWorkerEpoch.load(std::memory_order_acquire);
    size_t builtCntNow = 0u;
    {
        std::lock_guard<std::mutex> lk(g_QueueMutex);
        builtCntNow = g_BuiltSet.size();
    }
    const bool     sfColdStart      = rtCfg.enableSimpleFrontend && (builtCntNow < 1280u);
    const uint32_t maxDispatchBatch = sfColdStart ? 224u : (rtCfg.enableSimpleFrontend ? 96u : 48u);
    const size_t   maxInFlightJobs  = sfColdStart ? 512u : (rtCfg.enableSimpleFrontend ? 256u : 128u);
    const double   maxDispMs        = sfColdStart ? 1.60 : (rtCfg.enableSimpleFrontend ? 0.45 : 0.16);
    uint32_t dispatched = 0u;
    while (dispatched < maxDispatchBatch && (inFlightJobs + dispatched) < maxInFlightJobs) {
        SubchunkKey key{};
        bool        isBlockEdit = false;
        {
            std::lock_guard<std::mutex> lk(g_QueueMutex);
            if (g_DirtyQueue.empty()) break;
            key = g_DirtyQueue.front();
            g_DirtyQueue.pop_front();
            g_QueuedSet.erase(key);
            isBlockEdit = (g_BlockEditKeys.erase(key) > 0u);
        }

        std::shared_ptr<void> lcC = SafeGetExistingChunk(chunkSrc, key.cx, key.cz, mStructs.csGetExistingChunkVidx);
        if (!lcC) {
            // Unloaded chunk != empty subchunk: NEVER blacklist in g_EmptyBuildCounts; retry gently when Bedrock finishes streaming it!
            g_LastBuildErr.store(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(g_QueueMutex);
            const uint32_t jitter = (static_cast<uint32_t>(key.cx * 73856093 ^ key.cy * 19349663 ^ key.cz * 83492791)) & 15u;
            g_EmptyRetryFrame[key] = g_EmptyRetryTick + 12u + jitter;
            if (g_NearResetRetryQueue.size() < 2048u) {
                g_NearResetRetryQueue.push_back(NearResetRetryItem{ key, g_TicksSinceWorldReset + 15u });
            }
        } else {
            PendingMeshJob job{};
            job.key         = key;
            job.isBlockEdit = isBlockEdit;
            job.camCx       = camCx;
            job.camCz       = camCz;
            job.worldEpoch  = curWorkerEp;
            job.lcC         = std::move(lcC);
            job.lcPX        = SafeGetExistingChunk(chunkSrc, key.cx + 1, key.cz, mStructs.csGetExistingChunkVidx);
            job.lcNX        = SafeGetExistingChunk(chunkSrc, key.cx - 1, key.cz, mStructs.csGetExistingChunkVidx);
            job.lcPZ        = SafeGetExistingChunk(chunkSrc, key.cx, key.cz + 1, mStructs.csGetExistingChunkVidx);
            job.lcNZ        = SafeGetExistingChunk(chunkSrc, key.cx, key.cz - 1, mStructs.csGetExistingChunkVidx);
            {
                std::lock_guard<std::mutex> jlk(g_MeshJobMutex);
                if (isBlockEdit) g_MeshJobs.push_front(std::move(job));
                else             g_MeshJobs.push_back(std::move(job));
            }
            ++dispatched;
        }

        LARGE_INTEGER tNow{};
        QueryPerformanceCounter(&tNow);
        if (static_cast<double>(tNow.QuadPart - tDisp0.QuadPart) * mQpcToMs >= maxDispMs) break;
    }
    if (dispatched > 0u) {
        g_MeshJobCv.notify_one();
    }

    // A1: Throttled live client LevelChunk RAM capture for BedrockLOD (Realms + local, <=6 chunks, <0.25ms/tick)
    // Reusable thread_local buffer prevents stack overflow and eliminates per-chunk heap allocations.
    if (chunkSrc != nullptr && interop::InteropHost::Instance().WantsLiveChunkSnapshots()) {
        // Live Biome-Relative Encrypted-Pack Shift publisher (0 pop, 0 spawn re-queue, grades all DL0..DL5 on GPU!)
        const uint32_t packShiftMod = isLowPower ? 120u : (stationary ? 60u : 15u);
        if ((++mPackShiftTick % packShiftMod) == 1u) {
            uint32_t liveG = 0u, liveF = 0u;
            if (dxr::RenderDragonUnpackPass::TryGetLivePackColors(liveG, liveF) && (liveG != 0u || liveF != 0u)) {
                if (auto camLc = SafeGetExistingChunk(chunkSrc, camCx, camCz, mStructs.csGetExistingChunkVidx)) {
                    LiveBiomePalette camQ[16]{};
                    if (TryReadChunk3dBiomeQuartsSafe(camLc.get(), mStructs, std::clamp(camCy * 16, -64, 319), camQ)) {
                        const LiveBiomePalette& refP = camQ[5];
                        auto encodeShift24 = [](uint32_t liveRgb, float refR, float refG, float refB) noexcept -> uint32_t {
                            if (liveRgb == 0u || refG < 18.0f) return 0u;
                            const float lr = static_cast<float>((liveRgb >> 16u) & 0xFFu);
                            const float lg = static_cast<float>((liveRgb >> 8u)  & 0xFFu);
                            const float lb = static_cast<float>( liveRgb         & 0xFFu);
                            const float dr = std::fabs(lr - refR) + std::fabs(lg - refG) + std::fabs(lb - refB);
                            if (dr <= 22.0f) return 0u;
                            auto enc = [](float num, float den) noexcept -> uint32_t {
                                const float mul = std::clamp(num / std::max(den, 18.0f), 0.65f, 1.35f);
                                return static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround((mul - 0.50f) * 200.0f)), 1, 255));
                            };
                            return (enc(lr, refR) << 16u) | (enc(lg, refG) << 8u) | enc(lb, refB);
                        };
                        // Compare against textured vanilla reference (grass_top ~0.78, leaves ~0.62) to match ApplyLiveBiomeTint 1:1
                        const uint32_t gSh = encodeShift24(liveG, refP.gr * 0.78f, refP.gg * 0.78f, refP.gb * 0.78f);
                        const uint32_t fSh = encodeShift24(liveF, refP.fr * 0.62f, refP.fg * 0.62f, refP.fb * 0.62f);
                        dxr::RenderDragonUnpackPass::SetLivePackShiftRgb24(gSh, fSh);
                        const uint64_t curRecapEpoch = mLastWorldResetEpoch + 1ull;
                        if (mLastLivePackRecapEpoch != curRecapEpoch && (gSh != 0u || fSh != 0u)) {
                            mLastLivePackRecapEpoch = curRecapEpoch;
                            if (mLogFn != nullptr) {
                                char lpbuf[192]{};
                                std::snprintf(lpbuf, sizeof(lpbuf),
                                              "[LIVE_PACK_SHIFT] Active GPU shift grass=0x%06X foliage=0x%06X (live=0x%06X/0x%06X)",
                                              gSh, fSh, liveG, liveF);
                                mLogFn(lpbuf);
                            }
                        }
                    }
                }
            }
        }
        g_LiveLodCamCx.store(camCx, std::memory_order_relaxed);
        g_LiveLodCamCz.store(camCz, std::memory_order_relaxed);
        LARGE_INTEGER tLod0{};
        QueryPerformanceCounter(&tLod0);
        const int32_t dimId = static_cast<int32_t>(core::SettingsStore::Instance().Telemetry().activeDimensionId);
        static thread_local std::unique_ptr<BedrockLodLiveChunkV1> tlSnap;
        if (!tlSnap) tlSnap = std::make_unique<BedrockLodLiveChunkV1>();
        const uint32_t maxLodCaptures = isLowPower ? 1u : (stationary ? 1u : 4u);
        for (uint32_t lodDone = 0u; lodDone < maxLodCaptures; ++lodDone) {
            Chunk2DKey ck{};
            bool isUrgentEdit = false;
            {
                std::lock_guard<std::mutex> llk(g_LiveLodMutex);
                if (g_LiveLodQueue.empty()) break;
                // Priority selection: urgent block edits first, then strictly closest chunk to camera!
                size_t bestIdx = 0u;
                bool bestUrgent = (g_LiveLodUrgentSet.find(g_LiveLodQueue[0u]) != g_LiveLodUrgentSet.end());
                int32_t bestDist = std::max(std::abs(g_LiveLodQueue[0u].cx - camCx), std::abs(g_LiveLodQueue[0u].cz - camCz));
                for (size_t qi = 1u; qi < g_LiveLodQueue.size(); ++qi) {
                    const Chunk2DKey& cand = g_LiveLodQueue[qi];
                    const bool candUrgent = (g_LiveLodUrgentSet.find(cand) != g_LiveLodUrgentSet.end());
                    const int32_t candDist = std::max(std::abs(cand.cx - camCx), std::abs(cand.cz - camCz));
                    if ((candUrgent && !bestUrgent) || (candUrgent == bestUrgent && candDist < bestDist)) {
                        bestIdx    = qi;
                        bestUrgent = candUrgent;
                        bestDist   = candDist;
                    }
                }
                ck = g_LiveLodQueue[bestIdx];
                g_LiveLodQueue[bestIdx] = g_LiveLodQueue.back();
                g_LiveLodQueue.pop_back();
                g_LiveLodQueuedSet.erase(ck);
                isUrgentEdit = (g_LiveLodUrgentSet.erase(ck) > 0u);
            }
            if (CaptureLiveLodChunkSnapshot(chunkSrc, ck.cx, ck.cz, dimId, mStructs, *tlSnap)) {
                tlSnap->_pad0 = isUrgentEdit ? 1u : 0u;
                interop::InteropHost::Instance().NotifyLiveChunkSnapshot(*tlSnap);
                std::lock_guard<std::mutex> llk(g_LiveLodMutex);
                g_LiveLodSubchunkMask[ck] = tlSnap->subchunkMask;
            }
            LARGE_INTEGER tLodNow{};
            QueryPerformanceCounter(&tLodNow);
            if (static_cast<double>(tLodNow.QuadPart - tLod0.QuadPart) * mQpcToMs >= 0.08) break;
        }
    }

    if (mStreamedCount.load(std::memory_order_relaxed) == 0u) {
        ++mZeroTickCount;
        if (mZeroTickCount >= 10u && !mLoggedDiag && mLogFn != nullptr) {
            mLoggedDiag = true;
            size_t dirtySz = 0u;
            {
                std::lock_guard<std::mutex> lk(g_QueueMutex);
                dirtySz = g_DirtyQueue.size();
            }
            char dbuf[192]{};
            std::snprintf(
                dbuf, sizeof(dbuf),
                "[STANDALONE_CHUNKS_DIAG] chunkSrc=%p dirty=%zu buildHits=%u lastErr=%d",
                chunkSrc, dirtySz, g_BuildHits.load(std::memory_order_relaxed),
                g_LastBuildErr.load(std::memory_order_relaxed)
            );
            mLogFn(dbuf);
        }
    }

    LARGE_INTEGER tEnd{};
    QueryPerformanceCounter(&tEnd);
    const double totalMs = static_cast<double>(tEnd.QuadPart - t0.QuadPart) * mQpcToMs;
    mBridge->RecordStreamerMs(totalMs);
}

} // namespace vibrantpt::standalone
