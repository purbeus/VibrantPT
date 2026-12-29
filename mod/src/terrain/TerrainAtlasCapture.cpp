#include "terrain/TerrainAtlasCapture.h"
#include "core/AsyncLogger.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vibrantpt::terrain {

namespace {

constexpr uint32_t MakeBlockFaceKey(uint16_t blockId, uint8_t faceDir) noexcept {
    return (static_cast<uint32_t>(blockId) << 3u) | (static_cast<uint32_t>(faceDir) & 7u);
}

bool Create1x1DefaultTexture(
    ID3D12Device*                           device,
    DXGI_FORMAT                             format,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTex
) noexcept {
    if (device == nullptr) return false;

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width              = 1ull;
    desc.Height             = 1u;
    desc.DepthOrArraySize   = 1u;
    desc.MipLevels          = 1u;
    desc.Format             = format;
    desc.SampleDesc.Count   = 1u;
    desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags              = D3D12_RESOURCE_FLAG_NONE;

    return SUCCEEDED(device->CreateCommittedResource(
        &hp,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        nullptr,
        IID_PPV_ARGS(outTex.ReleaseAndGetAddressOf())
    ));
}

} // namespace

TerrainAtlasCapture& TerrainAtlasCapture::Instance() noexcept {
    static TerrainAtlasCapture* sInstance = new TerrainAtlasCapture();
    return *sInstance;
}

bool TerrainAtlasCapture::Initialize(ID3D12Device* device) noexcept {
    if (device == nullptr) {
        return false;
    }
    if (mInitialized && mDevice.Get() == device) {
        return true;
    }

    Shutdown();
    mDevice = device;

    if (!CreateFallbackDummyTextures(device)) {
        Shutdown();
        return false;
    }

    // Attempt late-bind of BedrockInjector's BedrockHostApiV2 for BlockVisualRegistry fallback.
    if (mHostApiV2.load(std::memory_order_acquire) == nullptr) {
        HMODULE hostMod = GetModuleHandleW(L"BedrockInjector.dll");
        if (hostMod != nullptr) {
            auto queryFn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV2>(
                GetProcAddress(hostMod, "BedrockInjector_QueryHostApiV2")
            );
            if (queryFn != nullptr) {
                const BedrockHostApiV2* api = queryFn(BEDROCK_HOST_API_ABI_V2);
                if (api != nullptr && api->structSize >= sizeof(BedrockHostApiV2)) {
                    mHostApiV2.store(api, std::memory_order_release);
                }
            }
        }
    }

    mInitialized = true;
    return true;
}

void TerrainAtlasCapture::Shutdown() noexcept {
    mInitialized = false;
    {
        std::unique_lock<std::shared_mutex> lk(mTexMutex);
        mTrackedTextures.clear();
        mLatched = {};
        mTrackedCandidateCount.store(0u, std::memory_order_relaxed);
    }
    mDummyNormalTex.Reset();
    mDummyMersTex.Reset();
    mDummyAlbedoTex.Reset();
    mDevice.Reset();
}

bool TerrainAtlasCapture::CreateFallbackDummyTextures(ID3D12Device* device) noexcept {
    return Create1x1DefaultTexture(device, DXGI_FORMAT_R8G8B8A8_UNORM, mDummyAlbedoTex) &&
           Create1x1DefaultTexture(device, DXGI_FORMAT_R8G8B8A8_UNORM, mDummyMersTex) &&
           Create1x1DefaultTexture(device, DXGI_FORMAT_R8G8B8A8_UNORM, mDummyNormalTex);
}

bool TerrainAtlasCapture::IsSupportedAtlasFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
        return true;
    default:
        return false;
    }
}

bool TerrainAtlasCapture::IsSrgbFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

bool TerrainAtlasCapture::IsNormalOnlyFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT TerrainAtlasCapture::SanitizeSrvFormat(DXGI_FORMAT resFmt, DXGI_FORMAT srvFmt) noexcept {
    const DXGI_FORMAT effective = (srvFmt != DXGI_FORMAT_UNKNOWN) ? srvFmt : resFmt;
    switch (effective) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:      return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:      return DXGI_FORMAT_BC7_UNORM;
    default:                            return effective;
    }
}

void TerrainAtlasCapture::OnCreateCommittedResource(
    ID3D12Resource*            resource,
    const D3D12_RESOURCE_DESC& desc
) noexcept {
    if (resource == nullptr || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        return;
    }
    if (desc.DepthOrArraySize != 1u || desc.SampleDesc.Count > 1u) {
        return;
    }

    const uint32_t w = static_cast<uint32_t>(desc.Width);
    const uint32_t h = desc.Height;
    if (w < 256u || h < 256u || w > 16384u || h > 16384u) {
        return;
    }
    if (!IsPowerOfTwo(w) || !IsPowerOfTwo(h)) {
        return;
    }
    // Terrain atlases are 1:1 or 2:1 (e.g., 1024x512, 2048x1024, 2048x2048, 4096x2048, 4096x4096)
    const bool validAspect = (w == h) || (w == h * 2u) || (h == w * 2u);
    if (!validAspect || !IsSupportedAtlasFormat(desc.Format)) {
        return;
    }

    const bool isRt  = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool isDsv = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const bool isUav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (isRt || isDsv) {
        return;
    }

    std::unique_lock<std::shared_mutex> lk(mTexMutex);
    if (mTrackedTextures.size() > 2048u) {
        // Bound map growth during long sessions with resource-pack reloads
        mTrackedTextures.clear();
        mLatched = {};
    }

    TrackedTexInfo& info = mTrackedTextures[resource];
    info.width          = w;
    info.height         = h;
    info.mipLevels      = desc.MipLevels;
    info.arraySize      = desc.DepthOrArraySize;
    info.resourceFormat = desc.Format;
    info.isRenderTarget = isRt;
    info.isDepthStencil = isDsv;
    info.isUav          = isUav;
    info.firstSeenSeq   = ++mEventSeq;
    mTrackedCandidateCount.store(static_cast<uint32_t>(mTrackedTextures.size()), std::memory_order_relaxed);
}

void TerrainAtlasCapture::OnCreateShaderResourceView(
    ID3D12Device*                          device,
    ID3D12Resource*                        resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE            destDescriptor
) noexcept {
    (void)device;
    (void)destDescriptor;
    if (resource == nullptr) {
        return;
    }
    if (desc != nullptr && desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) {
        return;
    }

    std::unique_lock<std::shared_mutex> lk(mTexMutex);
    auto it = mTrackedTextures.find(resource);
    if (it == mTrackedTextures.end()) {
        // Resource created before hook install — inspect descriptor once on SRV creation.
        const D3D12_RESOURCE_DESC rd = resource->GetDesc();
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            rd.DepthOrArraySize != 1u ||
            rd.SampleDesc.Count > 1u ||
            (rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0) {
            return;
        }
        const uint32_t w = static_cast<uint32_t>(rd.Width);
        const uint32_t h = rd.Height;
        const bool validAspect = (w == h) || (w == h * 2u) || (h == w * 2u);
        if (w < 256u || h < 256u || !IsPowerOfTwo(w) || !IsPowerOfTwo(h) || !validAspect ||
            !IsSupportedAtlasFormat(rd.Format)) {
            return;
        }
        TrackedTexInfo info{};
        info.width          = w;
        info.height         = h;
        info.mipLevels      = rd.MipLevels;
        info.arraySize      = rd.DepthOrArraySize;
        info.resourceFormat = rd.Format;
        info.isUav          = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        info.firstSeenSeq   = ++mEventSeq;
        it = mTrackedTextures.emplace(resource, info).first;
        mTrackedCandidateCount.store(static_cast<uint32_t>(mTrackedTextures.size()), std::memory_order_relaxed);
    }

    TrackedTexInfo& info = it->second;
    if (desc != nullptr && desc->Format != DXGI_FORMAT_UNKNOWN) {
        info.srvFormat = desc->Format;
    } else if (info.srvFormat == DXGI_FORMAT_UNKNOWN) {
        info.srvFormat = info.resourceFormat;
    }

    EvaluateAndLatchLocked(resource, info);
}

void TerrainAtlasCapture::OnCopyTextureRegion(
    ID3D12GraphicsCommandList*         cmdList,
    const D3D12_TEXTURE_COPY_LOCATION* dst,
    UINT                               dstX,
    UINT                               dstY,
    UINT                               dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* src,
    const D3D12_BOX*                   srcBox
) noexcept {
    (void)cmdList;
    (void)dstZ;
    (void)src;
    if (dst == nullptr || dst->pResource == nullptr) {
        return;
    }

    std::unique_lock<std::shared_mutex> lk(mTexMutex);
    auto it = mTrackedTextures.find(dst->pResource);
    if (it == mTrackedTextures.end()) {
        return;
    }

    TrackedTexInfo& info = it->second;
    info.lastCopySeq = ++mEventSeq;

    bool isSubRect = (dstX > 0u || dstY > 0u);
    if (!isSubRect && srcBox != nullptr) {
        const uint32_t bw = (srcBox->right > srcBox->left) ? (srcBox->right - srcBox->left) : 0u;
        const uint32_t bh = (srcBox->bottom > srcBox->top) ? (srcBox->bottom - srcBox->top) : 0u;
        isSubRect = (bw > 0u && bw < info.width) || (bh > 0u && bh < info.height);
    }

    if (isSubRect) {
        if (info.subRectCopies < 100000u) {
            ++info.subRectCopies;
        }
    } else {
        if (info.fullCopies < 100000u) {
            ++info.fullCopies;
        }
    }

    // Re-score once upload traffic distinguishes the live terrain atlas (especially flipbook tiles).
    if (info.subRectCopies == 1u || info.subRectCopies == 8u || info.subRectCopies == 32u || info.fullCopies == 1u) {
        EvaluateAndLatchLocked(dst->pResource, info);
    }
}

void TerrainAtlasCapture::EvaluateAndLatchLocked(ID3D12Resource* res, TrackedTexInfo& info) noexcept {
    if (res == nullptr || info.isRenderTarget || info.isDepthStencil) {
        return;
    }

    const DXGI_FORMAT fmt = SanitizeSrvFormat(info.resourceFormat, info.srvFormat);
    if (!IsSupportedAtlasFormat(fmt)) {
        return;
    }

    const bool isSrgb       = IsSrgbFormat(fmt);
    const bool isNormalOnly = IsNormalOnlyFormat(fmt);

    // Base geometry score shared by terrain atlases (512..4096, 2:1 or 1:1, mipmapped).
    uint32_t baseScore = 0u;
    if (info.width >= 1024u && info.height >= 512u) {
        baseScore += 40u;
    } else if (info.width >= 512u && info.height >= 256u) {
        baseScore += 20u;
    }
    if (info.width >= 2048u && info.height >= 1024u) {
        baseScore += 20u; // HD / Marketplace packs (e.g. Actions & Stuff, 2048x1024 / 2048x2048 / 4096x2048)
    }
    if (info.width == info.height * 2u) {
        baseScore += 25u; // Signature Bedrock atlas.terrain 2:1 layout
    } else if (info.width == info.height) {
        baseScore += 18u; // Square terrain atlas layout
    }
    if (info.mipLevels >= 4u) {
        baseScore += 25u; // Terrain atlases always carry a mipchain (4..12 mips); UI atlases typically have 1 mip
    } else if (info.mipLevels >= 2u) {
        baseScore += 10u;
    }
    if (!info.isUav) {
        baseScore += 10u;
    }

    // Active sub-rect upload / animated flipbook boost (strongest discriminator for atlas.terrain).
    const uint32_t copyBoost = (std::min)(info.subRectCopies * 2u, 40u) + (info.fullCopies > 0u ? 10u : 0u);

    // 1. Albedo score
    uint32_t albScore = 0u;
    if (!isNormalOnly && info.width >= 512u && info.height >= 256u) {
        albScore = baseScore + copyBoost + (isSrgb ? 25u : 10u);
    }

    // 2. MERS companion atlas score (linear RGBA8, matches latched albedo dims, distinct resource)
    uint32_t mersScore = 0u;
    const bool matchesAlbedoDims =
        (mLatched.albedoResource != nullptr) &&
        (mLatched.albedoResource != res) &&
        (info.width == mLatched.albedoWidth) &&
        (info.height == mLatched.albedoHeight);
    if (!isSrgb && !isNormalOnly && (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_BC7_UNORM)) {
        if (matchesAlbedoDims) {
            mersScore = baseScore + 45u + (info.fullCopies > 0u ? 15u : 0u);
        }
    }

    // 3. Normal atlas score (BC5/RG8 or linear RGBA8 companion distinct from albedo & MERS)
    uint32_t normScore = 0u;
    const bool distinctFromAlbMers =
        (res != mLatched.albedoResource) && (res != mLatched.mersResource);
    if (distinctFromAlbMers && !isSrgb) {
        if (isNormalOnly && (matchesAlbedoDims || (info.width >= 1024u && info.mipLevels >= 4u))) {
            normScore = baseScore + 60u;
        } else if (matchesAlbedoDims && mLatched.mersResource != nullptr) {
            normScore = baseScore + 35u;
        }
    }

    info.albedoScore = albScore;
    info.mersScore   = mersScore;
    info.normalScore = normScore;

    bool changed = false;

    // Require strong confidence (>= 75) to latch albedo atlas.terrain so random UI/font sheets are ignored.
    if (albScore >= 75u && (mLatched.albedoResource == nullptr || albScore > mLatched.albedoScore ||
        (res == mLatched.albedoResource && albScore >= mLatched.albedoScore))) {
        if (mLatched.albedoResource != res || mLatched.albedoWidth != info.width || mLatched.albedoHeight != info.height) {
            changed = true;
        }
        mLatched.albedoResource = res;
        mLatched.albedoFormat   = fmt;
        mLatched.albedoWidth    = info.width;
        mLatched.albedoHeight   = info.height;
        mLatched.albedoMips     = info.mipLevels;
        mLatched.albedoScore    = albScore;
        info.assignedRole       = AtlasRole::Albedo;
    } else if (mersScore >= 85u && (mLatched.mersResource == nullptr || mersScore > mLatched.mersScore)) {
        if (mLatched.mersResource != res) {
            changed = true;
        }
        mLatched.mersResource = res;
        mLatched.mersFormat   = fmt;
        mLatched.mersWidth    = info.width;
        mLatched.mersHeight   = info.height;
        mLatched.mersScore    = mersScore;
        info.assignedRole     = AtlasRole::Mers;
    } else if (normScore >= 80u && (mLatched.normalResource == nullptr || normScore > mLatched.normalScore)) {
        if (mLatched.normalResource != res) {
            changed = true;
        }
        mLatched.normalResource = res;
        mLatched.normalFormat   = fmt;
        mLatched.normalWidth    = info.width;
        mLatched.normalHeight   = info.height;
        mLatched.normalScore    = normScore;
        info.assignedRole       = AtlasRole::Normal;
    }

    if (changed) {
        const uint64_t rev = mAtlasRevision.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        mLatched.revision  = rev;
        if (mDiagLogCount < 8u) {
            ++mDiagLogCount;
            char buf[256]{};
            std::snprintf(
                buf, sizeof(buf),
                "[TERRAIN_ATLAS] latch rev=%llu alb=%ux%u(fmt=%u,s=%u) mers=%ux%u(s=%u) norm=%ux%u(s=%u)",
                static_cast<unsigned long long>(rev),
                mLatched.albedoWidth, mLatched.albedoHeight, static_cast<unsigned>(mLatched.albedoFormat), mLatched.albedoScore,
                mLatched.mersWidth, mLatched.mersHeight, mLatched.mersScore,
                mLatched.normalWidth, mLatched.normalHeight, mLatched.normalScore
            );
            core::AsyncLogger::Instance().LogCalibration(buf);
        }
    }
}

void TerrainAtlasCapture::ConfirmBoundTerrainAtlases(
    ID3D12Resource* albedoRes,
    ID3D12Resource* mersRes,
    ID3D12Resource* normalRes
) noexcept {
    std::unique_lock<std::shared_mutex> lk(mTexMutex);
    bool changed = false;

    auto applyRole = [&](ID3D12Resource* res, AtlasRole role) {
        if (res == nullptr) return;
        auto it = mTrackedTextures.find(res);
        uint32_t w = 0u, h = 0u;
        uint16_t mips = 1u;
        DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (it != mTrackedTextures.end()) {
            w    = it->second.width;
            h    = it->second.height;
            mips = it->second.mipLevels;
            fmt  = SanitizeSrvFormat(it->second.resourceFormat, it->second.srvFormat);
            it->second.assignedRole = role;
        } else {
            const D3D12_RESOURCE_DESC rd = res->GetDesc();
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
            w    = static_cast<uint32_t>(rd.Width);
            h    = rd.Height;
            mips = rd.MipLevels;
            fmt  = SanitizeSrvFormat(rd.Format, DXGI_FORMAT_UNKNOWN);
        }

        if (role == AtlasRole::Albedo && mLatched.albedoResource != res) {
            mLatched.albedoResource = res;
            mLatched.albedoFormat   = fmt;
            mLatched.albedoWidth    = w;
            mLatched.albedoHeight   = h;
            mLatched.albedoMips     = mips;
            mLatched.albedoScore    = 1000u;
            changed = true;
        } else if (role == AtlasRole::Mers && mLatched.mersResource != res) {
            mLatched.mersResource = res;
            mLatched.mersFormat   = fmt;
            mLatched.mersWidth    = w;
            mLatched.mersHeight   = h;
            mLatched.mersScore    = 1000u;
            changed = true;
        } else if (role == AtlasRole::Normal && mLatched.normalResource != res) {
            mLatched.normalResource = res;
            mLatched.normalFormat   = fmt;
            mLatched.normalWidth    = w;
            mLatched.normalHeight   = h;
            mLatched.normalScore    = 1000u;
            changed = true;
        }
    };

    applyRole(albedoRes, AtlasRole::Albedo);
    applyRole(mersRes, AtlasRole::Mers);
    applyRole(normalRes, AtlasRole::Normal);

    if (changed) {
        mLatched.revision = mAtlasRevision.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    }
}

void TerrainAtlasCapture::OnWorldReset() noexcept {
    std::unique_lock<std::shared_mutex> lk(mTexMutex);
    // Keep resource metadata? No — Bedrock may recreate atlas.terrain on pack/world switch;
    // reset latched pointers so we never dereference freed textures.
    mTrackedTextures.clear();
    mLatched = {};
    mTrackedCandidateCount.store(0u, std::memory_order_relaxed);
    mAtlasRevision.fetch_add(1ull, std::memory_order_acq_rel);
}

void TerrainAtlasCapture::OnBeforeResize() noexcept {
    // Resize does not destroy terrain atlases; keep latched pointers intact unless world resets.
}

CapturedAtlasBindings TerrainAtlasCapture::Snapshot() const noexcept {
    std::shared_lock<std::shared_mutex> lk(mTexMutex);
    return mLatched;
}

uint32_t TerrainAtlasCapture::WriteAtlasSrvs(
    ID3D12Device*               device,
    D3D12_CPU_DESCRIPTOR_HANDLE srvBase,
    uint32_t                    descriptorIncSize
) const noexcept {
    if (device == nullptr || descriptorIncSize == 0u) {
        return 0u;
    }

    const CapturedAtlasBindings snap = Snapshot();
    uint32_t boundMask = 0u;

    auto writeOne = [&](uint32_t slot, ID3D12Resource* res, DXGI_FORMAT fmt, ID3D12Resource* dummy, uint32_t bit) {
        D3D12_CPU_DESCRIPTOR_HANDLE dst{};
        dst.ptr = srvBase.ptr + static_cast<SIZE_T>(slot) * descriptorIncSize;

        ID3D12Resource* target = (res != nullptr) ? res : dummy;
        if (target == nullptr) {
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                  = (res != nullptr && fmt != DXGI_FORMAT_UNKNOWN) ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
        d.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels     = (res != nullptr) ? UINT_MAX : 1u;
        device->CreateShaderResourceView(target, &d, dst);
        if (res != nullptr) {
            boundMask |= bit;
        }
    };

    writeOne(0u, snap.HasAlbedo() ? snap.albedoResource : nullptr, snap.albedoFormat, mDummyAlbedoTex.Get(), 1u << 0);
    writeOne(1u, snap.HasMers() ? snap.mersResource : nullptr, snap.mersFormat, mDummyMersTex.Get(), 1u << 1);
    writeOne(2u, snap.HasNormal() ? snap.normalResource : nullptr, snap.normalFormat, mDummyNormalTex.Get(), 1u << 2);
    return boundMask;
}

void TerrainAtlasCapture::RegisterBlockFaceUv(
    uint16_t                 blockId,
    uint8_t                  faceDir,
    const BlockAtlasUvEntry& entry
) noexcept {
    if (faceDir >= static_cast<uint8_t>(FaceDirection::Count)) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(mUvMutex);
    mBlockFaceUvMap[MakeBlockFaceKey(blockId, faceDir)] = entry;
}

void TerrainAtlasCapture::RegisterBlockUniformUv(
    uint16_t                 blockId,
    const BlockAtlasUvEntry& entry
) noexcept {
    std::unique_lock<std::shared_mutex> lk(mUvMutex);
    for (uint8_t f = 0u; f < static_cast<uint8_t>(FaceDirection::Count); ++f) {
        mBlockFaceUvMap[MakeBlockFaceKey(blockId, f)] = entry;
    }
}

void TerrainAtlasCapture::BindHostApiV2(const BedrockHostApiV2* hostApi) noexcept {
    mHostApiV2.store(hostApi, std::memory_order_release);
}

bool TerrainAtlasCapture::PopulateBlockFallbackFromHostApi(
    uint16_t    blockId,
    const char* fullBlockName
) noexcept {
    if (fullBlockName == nullptr || fullBlockName[0] == '\0') {
        return false;
    }
    const BedrockHostApiV2* api = mHostApiV2.load(std::memory_order_acquire);
    if (api == nullptr || api->QueryBlockVisualByName == nullptr) {
        return false;
    }

    if (api->GetBlockVisualEpoch != nullptr) {
        const uint32_t curEpoch = api->GetBlockVisualEpoch();
        if (curEpoch != mLastHostVisualEpoch && mLastHostVisualEpoch != 0u) {
            std::unique_lock<std::shared_mutex> lk(mUvMutex);
            mBlockFaceUvMap.clear();
        }
        mLastHostVisualEpoch = curEpoch;
    }

    BedrockHostBlockVisualV2 vis{};
    if (api->QueryBlockVisualByName(fullBlockName, &vis) == 0 || vis.valid == 0u) {
        return false;
    }

    uint8_t quadFlags = 0u;
    if (vis.cutoutMaskId != 0u) {
        quadFlags |= (1u << 0); // TQUAD_FLAG_CUTOUT
    }
    if ((vis.flags & BEDROCK_SPAN_FLAG_WATER) != 0u) {
        quadFlags |= (1u << 1); // TQUAD_FLAG_WATER
    }
    if ((vis.flags & BEDROCK_SPAN_FLAG_FOLIAGE) != 0u) {
        quadFlags |= (1u << 2); // TQUAD_FLAG_FOLIAGE
    }
    if (vis.tintMode != 0u) {
        quadFlags |= (1u << 3); // TQUAD_FLAG_BIOME_TINT
    }

    BlockAtlasUvEntry topEntry{};
    topEntry.fallbackRgb24 = vis.topRgb24 & 0x00FFFFFFu;
    topEntry.cutoutMaskId  = vis.cutoutMaskId;
    topEntry.emissive4     = static_cast<uint8_t>(vis.blockLight4 & 0x0Fu);
    topEntry.roughness8    = ((vis.flags & BEDROCK_SPAN_FLAG_WATER) != 0u) ? 20u : 218u;
    topEntry.quadFlags6    = quadFlags;
    topEntry.valid         = 1u;

    BlockAtlasUvEntry sideEntry = topEntry;
    sideEntry.fallbackRgb24 = vis.sideRgb24 & 0x00FFFFFFu;

    std::unique_lock<std::shared_mutex> lk(mUvMutex);
    for (uint8_t f = 0u; f < static_cast<uint8_t>(FaceDirection::Count); ++f) {
        const uint32_t key = MakeBlockFaceKey(blockId, f);
        auto it = mBlockFaceUvMap.find(key);
        const BlockAtlasUvEntry& src = (f == static_cast<uint8_t>(FaceDirection::PosY)) ? topEntry : sideEntry;
        if (it != mBlockFaceUvMap.end() && it->second.duUnorm16 > 0u) {
            // Preserve live runtime atlas UV tile while updating fallback albedo/flags from BlockVisualRegistry.
            it->second.fallbackRgb24 = src.fallbackRgb24;
            it->second.cutoutMaskId  = src.cutoutMaskId;
            it->second.emissive4     = (std::max)(it->second.emissive4, src.emissive4);
            it->second.quadFlags6   |= src.quadFlags6;
        } else {
            mBlockFaceUvMap[key] = src;
        }
    }
    return true;
}

BlockAtlasUvEntry TerrainAtlasCapture::LookupBlockFace(
    uint16_t blockId,
    uint8_t  faceDir
) const noexcept {
    std::shared_lock<std::shared_mutex> lk(mUvMutex);
    auto it = mBlockFaceUvMap.find(MakeBlockFaceKey(blockId, faceDir));
    if (it != mBlockFaceUvMap.end()) {
        return it->second;
    }
    // Fallback to top face entry if side-specific entry is absent.
    auto topIt = mBlockFaceUvMap.find(MakeBlockFaceKey(blockId, static_cast<uint8_t>(FaceDirection::PosY)));
    if (topIt != mBlockFaceUvMap.end()) {
        return topIt->second;
    }
    return BlockAtlasUvEntry{};
}

} // namespace vibrantpt::terrain
