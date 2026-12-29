static const uint MAT_EMISSIVE_TIER_MASK  = 0x0Fu;
static const uint MAT_FLAG_FOLIAGE_CUTOUT = 0x10u;
static const uint MAT_FLAG_FIRST_PERSON_HAND  = 0x40u;

struct EntityMotionBox {
    float3 center;
    float  halfExtentXZ;
    float3 delta;
    float  halfExtentY;
    float  yawDelta;
    float3 _pad0;
};

cbuffer RdUnpackConstants : register(b0) {
    uint2 g_SrcSize;
    uint2 g_DstSize;
};

cbuffer RdCameraCB : register(b1) {
    row_major float4x4 g_ViewProj;
    row_major float4x4 g_InvViewProj;
    row_major float4x4 g_PrevViewProj;
    row_major float4x4 g_InvView;
    float4             g_CameraPos;
    float4             g_PrevCameraPos;
    uint               g_EntityCount;
    uint               g_DepthInverted;
    uint               g_EnableEntityMv;
    uint               g_Pad0;
};

Texture2D<float4>                 g_RdColorMetalSss    : register(t0);
Texture2D<uint4>                  g_RdEmissiveAmbRough : register(t1);
Texture2D<float4>                 g_RdNormal           : register(t2);
Texture2D<float>                  g_RdDepth            : register(t3);
StructuredBuffer<EntityMotionBox> g_EntityMotionBoxes  : register(t4);
Texture3D<uint>                   g_VoxelBlockIdTex    : register(t5);
Texture2D<float>                  g_PreActorDepth      : register(t6);
Texture2D<uint2>                  g_RdStencil          : register(t7);

RWTexture2D<unorm float4> g_DstC1    : register(u0);
RWTexture2D<unorm float4> g_DstC2    : register(u1);
RWTexture2D<float4>       g_DstC3    : register(u2);
RWTexture2D<float2>       g_DstC4    : register(u3);
RWTexture2D<float>        g_DstDepth  : register(u4);
RWByteAddressBuffer       g_PackStats : register(u5);

float3 SrgbToLinear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return select((c <= 0.04045), lo, hi);
}

float2 ComputeStaticMotionVector(float3 relP, float2 currUv) {
    float3 worldPos = g_CameraPos.xyz + relP;
    float4 prevClip = mul(float4(worldPos - g_PrevCameraPos.xyz, 1.0), g_PrevViewProj);
    if (abs(prevClip.w) <= 1e-5) {
        return float2(0.0, 0.0);
    }
    float2 prevNdc = prevClip.xy * rcp(prevClip.w);
    float2 prevUv  = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
    float2 mv      = prevUv - currUv;
    return (any(isnan(mv)) || any(isinf(mv))) ? float2(0.0, 0.0) : mv;
}

bool TryPatchEntityMotionVector(float3 relP, float2 currUv, out float2 outMv) {
    outMv = float2(0.0, 0.0);
    float3 worldPos = g_CameraPos.xyz + relP;

    uint  cnt     = min(g_EntityCount, 128u);
    float bestD2  = 1e20;
    uint  bestIdx = 0xFFFFFFFFu;

    [loop]
    for (uint i = 0u; i < cnt; ++i) {
        EntityMotionBox b = g_EntityMotionBoxes[i];
        float3 diff = abs(worldPos - b.center);
        if (diff.x <= b.halfExtentXZ && diff.z <= b.halfExtentXZ && diff.y <= b.halfExtentY) {
            float d2 = dot(diff, diff);
            if (d2 < bestD2) {
                bestD2  = d2;
                bestIdx = i;
            }
        }
    }

    if (bestIdx == 0xFFFFFFFFu) {
        return false;
    }

    EntityMotionBox mb = g_EntityMotionBoxes[bestIdx];
    float3 localPos = worldPos - mb.center;
    if (abs(mb.yawDelta) > 1e-4) {
        float rotW = 0.35 + 0.65 * saturate((worldPos.y - (mb.center.y - mb.halfExtentY * 0.25)) / max(mb.halfExtentY * 0.85, 0.25));
        float ang  = mb.yawDelta * rotW;
        float sA, cA;
        sincos(ang, sA, cA);
        float px = localPos.x * cA - localPos.z * sA;
        float pz = localPos.z * cA + localPos.x * sA;
        localPos.x = px;
        localPos.z = pz;
    }
    float3 prevWorld = (mb.center - mb.delta) + localPos;
    float4 prevClip  = mul(float4(prevWorld - g_PrevCameraPos.xyz, 1.0), g_PrevViewProj);
    if (abs(prevClip.w) <= 1e-5) {
        return false;
    }

    float2 prevNdc = prevClip.xy * rcp(prevClip.w);
    float2 prevUv  = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
    float2 mv      = prevUv - currUv;
    if (any(isnan(mv)) || any(isinf(mv))) {
        return false;
    }
    outMv = mv;
    return true;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    uint2 dstPx = tid.xy;
    if (dstPx.x >= g_DstSize.x || dstPx.y >= g_DstSize.y) {
        return;
    }

    float2 scale = float2(g_SrcSize) / float2(g_DstSize);
    // Unpack packed PBR precedence, boost & w89 exact 2x2/3x3 sub-pixel jitter controls from g_Pad0
    float packPbrBlend     = float(g_Pad0 & 0xFFu) * (1.0 / 255.0);
    float metalReflBoost   = 0.5 + float((g_Pad0 >> 8u) & 0xFFu) * (1.0 / 255.0);
    float dielecGlossBoost = 0.5 + float((g_Pad0 >> 16u) & 0xFFu) * (1.0 / 255.0);
    bool  genNormEnabled   = ((g_Pad0 >> 24u) & 1u) != 0u;
    bool  hasPreActorDepth = ((g_Pad0 >> 25u) & 1u) != 0u;
    uint  subOx            = (g_Pad0 >> 26u) & 3u;
    uint  subOy            = (g_Pad0 >> 28u) & 3u;
    bool  useExactSubPx    = ((g_Pad0 >> 30u) & 1u) != 0u;
    bool  isNetherDim      = ((g_Pad0 >> 31u) & 1u) != 0u;
    uint2 intScale         = max(g_SrcSize / max(g_DstSize, uint2(1u, 1u)), uint2(1u, 1u));
    uint2 srcPx            = useExactSubPx
        ? min(dstPx * intScale + uint2(subOx, subOy), g_SrcSize - 1u)
        : min(uint2((float2(dstPx) + 0.5) * scale), g_SrcSize - 1u);

    float depth     = g_RdDepth.Load(int3(srcPx, 0));
    bool  isActorPx = false;
    if (hasPreActorDepth) {
        float preActorD = g_PreActorDepth.Load(int3(srcPx, 0)).r;
        isActorPx = (g_DepthInverted != 0u) ? (depth > preActorD + 1e-6) : (depth < preActorD - 1e-6);
        // w81: Preserve thin/distant foreground entities inside 2x2 downsample cells so mobs emit crisp MVs.
        if (!isActorPx && g_SrcSize.x > g_DstSize.x) {
            uint2 baseSrc = min(uint2(float2(dstPx) * scale), g_SrcSize - 1u);
            float bestD   = depth;
            [unroll] for (uint dy = 0u; dy < 2u; ++dy) {
                [unroll] for (uint dx = 0u; dx < 2u; ++dx) {
                    uint2 cPx = min(baseSrc + uint2(dx, dy), g_SrcSize - 1u);
                    float cD  = g_RdDepth.Load(int3(cPx, 0));
                    float cP  = g_PreActorDepth.Load(int3(cPx, 0)).r;
                    bool  cA  = (g_DepthInverted != 0u) ? (cD > cP + 1e-6) : (cD < cP - 1e-6);
                    bool  cCloser = (g_DepthInverted != 0u) ? (cD > bestD) : (cD < bestD);
                    if (cA && (!isActorPx || cCloser)) {
                        isActorPx = true;
                        bestD     = cD;
                        srcPx     = cPx;
                        depth     = cD;
                    }
                }
            }
        }
    }

    bool  isSky = (g_DepthInverted == 0u) ? (depth >= 0.99999) : (depth <= 1e-5);
    if (isSky) {
        // w66/w72: Analytical infinite-distance rotational sky motion vectors aligned to output texel center
        // (zero downsample subpixel shift, zero translation parallax, neutral sky guide buffers for DLSS-RR).
        float2 currUv = (float2(srcPx) + 0.5) / float2(g_SrcSize);
        float2 ndc    = float2(currUv.x * 2.0 - 1.0, 1.0 - currUv.y * 2.0);
        float  farZ   = (g_DepthInverted == 0u) ? 0.999 : 0.001;
        float4 relH   = mul(float4(ndc, farZ, 1.0), g_InvViewProj);
        float3 skyDir = normalize(relH.xyz * ((abs(relH.w) > 1e-6) ? rcp(relH.w) : 1.0));
        float4 prevC  = mul(float4(skyDir, 0.0), g_PrevViewProj);
        float2 skyMv  = float2(0.0, 0.0);
        if (prevC.w > 1e-5) {
            float2 prevNdc = prevC.xy * rcp(prevC.w);
            float2 prevUv  = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
            float2 candMv  = prevUv - currUv;
            if (!any(isnan(candMv)) && !any(isinf(candMv))) skyMv = candMv;
        }
        g_DstC1[dstPx]    = float4(1.0, 1.0, 1.0, 0.0);
        g_DstC2[dstPx]    = float4(0.04, 0.04, 0.04, 1.0);
        g_DstC3[dstPx]    = float4(-skyDir, 0.0);
        g_DstC4[dstPx]    = skyMv;
        g_DstDepth[dstPx] = (g_DepthInverted == 0u) ? 1.0 : 0.0;
        return;
    }

    // 1. Color / Metalness / Subsurface (R8G8B8A8_UNORM)
    float4 c0           = g_RdColorMetalSss.Load(int3(srcPx, 0));
    float3 linearAlbedo = SrgbToLinear(c0.rgb);
    float  metalness    = saturate((c0.a - (128.0 / 255.0)) * (255.0 / 127.0));
    float  subsurface   = saturate(((127.0 / 255.0) - c0.a) * (255.0 / 127.0));

    // 2. Full 64-bit gbuf0Uint16 decode (DXIL + live verified):
    //    u.x[7:0]=emissive, u.x[15:8]=linearRoughness,
    //    u.y/u.z=RGBM blockLight (range 6.0),
    //    u.w[7:0]=8-bit skyLight, u.w[8]=actorFlag, u.w[11:9]=3-bit cardinal geoN (0=smooth, 1=X, 2=Y, 3=Z, bit2=sign)
    uint4  u               = g_RdEmissiveAmbRough.Load(int3(srcPx, 0));
    float  emissive        = float(u.x & 0xFFu) * (1.0 / 255.0);
    float  linearRoughness = clamp(float((u.x >> 8u) & 0xFFu) * (1.0 / 255.0), 0.04, 1.0);
    float3 blockLightRGB   = float3(float((u.y >> 8u) & 0xFFu), float(u.y & 0xFFu), float((u.z >> 8u) & 0xFFu)) *
                             (float(u.z & 0xFFu) * (6.0 / 65025.0));
    float  rawSkyLight     = float(u.w & 0xFFu) * (1.0 / 255.0);
    uint   cardGeoCode     = (u.w >> 9u) & 7u;
    uint   cardGeoAxis     = cardGeoCode & 3u;
    float  cardGeoSign     = ((cardGeoCode & 4u) != 0u) ? -1.0 : 1.0;
    uint   rdStencilS8     = g_RdStencil.Load(int3(srcPx, 0)).g;
    bool   isMeshFallbackPrepass = ((rdStencilS8 & 0x80u) != 0u);

    // 3. World-space octahedral normal + native Mojang motion vector (R16G16B16A16_FLOAT)
    float4 gbuf2   = g_RdNormal.Load(int3(srcPx, 0));
    float2 nRaw    = gbuf2.xy;
    float2 rdMvRaw = gbuf2.zw;
    float3 wn     = float3(nRaw.x, nRaw.y, 1.0 - abs(nRaw.x) - abs(nRaw.y));
    if (wn.z < 0.0) {
        wn.xy = (1.0 - abs(wn.yx)) * float2((wn.x >= 0.0) ? 1.0 : -1.0, (wn.y >= 0.0) ? 1.0 : -1.0);
    }
    float  wnLen2 = dot(wn, wn);
    float3 worldN = (wnLen2 > 1e-8) ? (wn * rsqrt(wnLen2)) : float3(0.0, 1.0, 0.0);

    // 4. Material flags (contract_abi.hlsli)
    uint matFlags = 0u;
    if (emissive > 0.02) {
        uint tier = uint(clamp(round(emissive * 15.0), 1.0, 15.0));
        matFlags |= (tier & MAT_EMISSIVE_TIER_MASK);
    }
    // w56: Only tag genuine foliage/cutout subsurface (deferred until after voxel class check so brewing stands aren't hijacked!)

    // 5. Self-consistent srcPx depth/UV unprojection + native per-bone ActorPrepass MVs + GPU-frame EntityMotionBox fallback
    // w81: Pair g_RdDepth[srcPx] strictly with srcUv = (srcPx + 0.5) / g_SrcSize so stationary cameras emit exact mv == (0,0)
    // and close-up oblique walls reconstruct on the exact block plane with zero DLSS-RR boil.
    float2 currUv = (float2(srcPx) + 0.5) / float2(g_SrcSize);
    float2 ndc    = float2(currUv.x * 2.0 - 1.0, 1.0 - currUv.y * 2.0);
    float4 relH   = mul(float4(ndc, depth, 1.0), g_InvViewProj);
    float3 relP   = relH.xyz * ((abs(relH.w) > 1e-6) ? rcp(relH.w) : 1.0);

    // w39k-1: Held/offhand items render cleanly in ItemInHandForwardPBR; no opaque eyeZ cutoff to clip wide-FOV corners.
    float2 mv                = ComputeStaticMotionVector(relP, currUv);
    float  entityMask        = isActorPx ? 0.75 : 0.0;
    bool   usedNativeActorMv = false;
    if (isActorPx) {
        // Verified via ActorPrepass.material.bin PS DXIL: SV_Target2.zw = (currNdc - prevNdc) * 0.5.
        // Convert to colortex4 D3D12 Y-down UV space (prevUv - currUv): (-gbuf2.z, +gbuf2.w).
        // Trust valid (0, 0) native actor MVs so stationary mobs/chests/shulkers don't fall back to coarse AABBs!
        float2 nativeMv = float2(-rdMvRaw.x, rdMvRaw.y);
        float  natLenSq = dot(nativeMv, nativeMv);
        if (!any(isnan(nativeMv)) && !any(isinf(nativeMv)) && natLenSq < 4.0) {
            mv                = nativeMv;
            usedNativeActorMv = true;
        }
    }
    if (!usedNativeActorMv && g_EnableEntityMv != 0u && g_EntityCount > 0u) {
        float2 entMv;
        if (TryPatchEntityMotionVector(relP, currUv, entMv)) {
            mv         = entMv;
            entityMask = 0.75;
        }
    }

    // Use Mojang's exact hardware 3-bit cardinal geometric normal from gbuf0Uint16.w[11:9]
    // instead of an approximate max(absN) > 0.78 threshold snap.
    float3 origWorldN = worldN;
    if (genNormEnabled && packPbrBlend < 0.99 && entityMask < 0.5 && subsurface <= 0.15 && cardGeoAxis != 0u) {
        float3 geoN = (cardGeoAxis == 1u) ? float3(cardGeoSign, 0.0, 0.0)
                    : (cardGeoAxis == 2u) ? float3(0.0, cardGeoSign, 0.0)
                                          : float3(0.0, 0.0, cardGeoSign);
        worldN      = normalize(lerp(geoN, worldN, packPbrBlend));
    }

    float3 worldPos      = g_CameraPos.xyz + relP;
    float  maxRelAxis    = max(abs(relP.x), max(abs(relP.y), abs(relP.z)));
    uint   blkClass      = 0u;
    bool   hasVoxelClass = (entityMask < 0.5 && maxRelAxis < 122.0);
    if (hasVoxelClass) {
        uint3 vc3      = uint3(int3(floor(worldPos + origWorldN * 0.05))) & 255u;
        uint  blkAbove = g_VoxelBlockIdTex.Load(int4(int3(vc3), 0));
        uint  blkUpY   = (origWorldN.y > 0.45) ? g_VoxelBlockIdTex.Load(int4(int3(uint3(int3(floor(worldPos + float3(0.0, 0.14, 0.0)))) & 255u), 0)) : 0u;
        if (blkAbove == 29u || blkUpY == 29u) {
            // w57: Exact hardware-aligned rail-underneath tag in col3.a (0.25) for unified day/night forward rail relighting
            // while keeping the underlying grass/hopper block's true material class intact in transparent rail gaps!
            entityMask = 0.25;
        }
        float3 inDir = (dot(relP, relP) > 1e-8) ? normalize(relP) : -origWorldN;
        uint3 vc1 = uint3(int3(floor(worldPos - origWorldN * 0.06))) & 255u;
        blkClass = g_VoxelBlockIdTex.Load(int4(int3(vc1), 0));
        if (blkClass == 0u) {
            uint3 vcIn = uint3(int3(floor(worldPos + inDir * 0.07))) & 255u;
            blkClass = g_VoxelBlockIdTex.Load(int4(int3(vcIn), 0));
        }
        if (blkClass == 0u) {
            uint3 vc2 = uint3(int3(floor(worldPos - origWorldN * 0.22))) & 255u;
            blkClass = g_VoxelBlockIdTex.Load(int4(int3(vc2), 0));
        }
        if (blkClass == 0u && blkAbove != 29u) {
            blkClass = blkAbove;
        }
    } else if (entityMask >= 0.5 && maxRelAxis < 122.0) {
        // w82: Ender Chest / Beacon block-entity pixels (entityMask == 0.75); recover voxel block class.
        float3 inDirE = (dot(relP, relP) > 1e-8) ? normalize(relP) : -origWorldN;
        uint   eCls   = g_VoxelBlockIdTex.Load(int4(int3(uint3(int3(floor(worldPos - origWorldN * 0.08))) & 255u), 0));
        if (eCls == 0u) eCls = g_VoxelBlockIdTex.Load(int4(int3(uint3(int3(floor(worldPos + inDirE * 0.08))) & 255u), 0));
        if (eCls == 12u || eCls == 13u || eCls == 25u || eCls == 56u || eCls == 59u || eCls == 61u || eCls == 65u || eCls == 66u) {
            blkClass = eCls;
        }
    }
    // w56: Systematic Native-MERS + 5-Tier Physical Material Model (replaces fragile per-block RGB heuristics!)
    bool isFoliageMat = (blkClass == 1u || blkClass == 64u) || (subsurface > 0.15 && blkClass != 26u && emissive <= 0.02 && blkClass == 0u);
    if (isFoliageMat) {
        matFlags |= MAT_FLAG_FOLIAGE_CUTOUT;
    }
    float3 s      = c0.rgb;
    float  sPeak  = max(s.r, max(s.g, s.b));
    float  sMin   = min(s.r, min(s.g, s.b));
    float  sChrom = sPeak - sMin;
    float  albLum = dot(linearAlbedo, float3(0.2126, 0.7152, 0.0722));
    float3 ipbrF0 = float3(0.032, 0.032, 0.032);
    float  ipbrR  = clamp(0.86 - (albLum - 0.24) * 0.12, 0.78, 0.94);
    uint   ipbrEmT = 0u;
    if (hasVoxelClass && blkClass != 57u && blkClass != 58u && blkClass != 25u) {
        if ((s.r > 0.52 && s.g > 0.14 && s.r > s.b * 1.65) || (s.b > 0.42 && s.g > 0.38 && s.b > s.r * 1.40)) {
            uint fCls = g_VoxelBlockIdTex.Load(int4(int3(uint3(int3(floor(worldPos + origWorldN * 0.06))) & 255u), 0));
            if (fCls == 57u || fCls == 58u) blkClass = fCls;
        }
    }

    // 1. Brewing stand checked BEFORE subsurface so 100% of the yellow-green/gold/orange blaze rod glows (stone/arms stay neutral-gray matte)
    if (blkClass == 26u) {
        ipbrF0 = float3(0.032, 0.032, 0.032);
        ipbrR  = 0.86;
        if (sChrom > 0.08 && max(s.r, s.g) > s.b + 0.08 && max(s.r, s.g) > 0.22) {
            ipbrEmT = 11u;
        }
    } else if (isFoliageMat) {
        // 2. Foliage & vegetation: strictly matte
        ipbrF0 = float3(0.020, 0.020, 0.020);
        ipbrR  = clamp(0.96 - albLum * 0.04, 0.90, 0.98);
    } else if (blkClass == 56u) {
        // w89: End Portal / End Gateway multi-layer parallax cosmic void starfield
        float3 vDir = (dot(relP, relP) > 1e-6) ? normalize(relP) : float3(0.0, -1.0, 0.0);
        float3 voidCol = float3(0.004, 0.008, 0.016);
        [unroll] for (uint li = 0u; li < 5u; ++li) {
            float  layerD = 2.0 + float(li) * 2.4;
            float3 pL     = worldPos + vDir * layerD;
            // v1.3 W3: 3-axis planar End Gateway / End Portal projection (zero vertical side-stripe stretch)
            float3 absGN  = abs(origWorldN);
            float2 projP  = (absGN.y >= absGN.x && absGN.y >= absGN.z) ? pL.xz : ((absGN.x >= absGN.z) ? pL.zy : pL.xy);
            float2 uvL    = projP * (1.2 + float(li) * 0.45) + float2(float(li) * 13.7, -float(li) * 9.3);
            int2   cell   = int2(floor(uvL));
            float2 fCell  = frac(uvL);
            uint   h      = (uint(cell.x) * 374761393u) ^ (uint(cell.y) * 668265263u) ^ (li * 1442695041u);
            h = (h ^ (h >> 13u)) * 1274126177u; h ^= (h >> 16u);
            float  spark  = step(0.915, float(h & 0xFFFFu) * (1.0 / 65535.0));
            float2 ctr    = float2(float((h >> 8u) & 255u), float((h >> 16u) & 255u)) * (0.6 / 255.0) + 0.2;
            float  rad    = length(fCell - ctr);
            float  star   = spark * smoothstep(0.24, 0.04, rad);
            float3 hue    = (li == 0u) ? float3(0.18, 0.72, 0.78) : ((li == 2u) ? float3(0.58, 0.34, 0.95) : float3(0.32, 0.88, 0.82));
            voidCol      += hue * (star * (0.95 / (1.0 + float(li) * 0.35)));
        }
        linearAlbedo = saturate(voidCol);
        ipbrF0       = float3(0.04, 0.04, 0.04);
        ipbrR        = 0.12;
        ipbrEmT      = 12u;
    } else if (blkClass == 59u) {
        // Dragon Egg v1.3 W3d (above metalness>0.45 so pack MERS never hijacks it; emTier>=1 protects tint from W6b natAlb)
        if (sPeak > 0.105 || sChrom > 0.045) {
            linearAlbedo = float3(0.66, 0.11, 1.00) * clamp(sPeak * 1.45, 0.55, 1.00);
            ipbrF0       = float3(0.04, 0.04, 0.04);
            ipbrR        = 0.38;
            ipbrEmT      = 12u;
        } else {
            linearAlbedo = float3(0.036, 0.008, 0.068);
            ipbrF0       = float3(0.085, 0.055, 0.125);
            ipbrR        = 0.26;
            ipbrEmT      = 1u;
        }
    } else if (blkClass == 3u) {
        // 3. Glass / Ice: smooth dielectric
        ipbrF0 = float3(0.035, 0.035, 0.035);
        ipbrR  = 0.06;
    } else if (blkClass == 30u || blkClass == 28u || (metalness > 0.45 && blkClass != 38u && blkClass != 39u && blkClass != 60u)) {
        // 4. Native Metals: drive metallic vs oxidized dielectric strictly from Mojang/pack MERS metalness + roughness
        float effMetal = (metalness > 0.04) ? metalness : ((blkClass == 30u || blkClass == 28u) ? saturate(1.0 - smoothstep(0.55, 0.85, linearRoughness)) : 0.0);
        float3 mF0     = clamp(lerp(float3(0.20, 0.20, 0.20), linearAlbedo * 0.88, 0.85) * metalReflBoost, float3(0.18, 0.18, 0.18), float3(0.88, 0.88, 0.88));
        float  mR      = clamp(lerp(0.26, linearRoughness, 0.55) * rcp(max(metalReflBoost, 0.5)), 0.14, 0.48);
        ipbrF0 = lerp(float3(0.045, 0.045, 0.045), mF0, effMetal);
        ipbrR  = lerp(clamp(linearRoughness, 0.48, 0.78), mR, effMetal);
    } else if (blkClass == 25u) {
        // Molten lava (voxel-verified class 25u; distant lava beyond 122m uses native gbuf0 emissive/blocklight)
        float heatFrac = saturate((s.r * 0.65 + s.g * 0.35 - 0.24) * 1.45);
        linearAlbedo = lerp(linearAlbedo, lerp(float3(0.95, 0.22, 0.005), float3(1.00, 0.46, 0.012), heatFrac), 0.48);
        ipbrF0  = float3(0.04, 0.04, 0.04);
        ipbrR   = lerp(0.56, 0.24, heatFrac);
        ipbrEmT = uint(clamp(round(lerp(10.0, 14.0, heatFrac)), 10.0, 14.0));
    } else if (blkClass == 57u || blkClass == 58u) {
        float flameHeat = saturate((max(s.r, max(s.g, s.b)) - 0.10) * 1.35);
        if (blkClass == 57u) { linearAlbedo = lerp(linearAlbedo, lerp(float3(1.00, 0.22, 0.008), float3(1.00, 0.54, 0.035), flameHeat), 0.45); }
        else { linearAlbedo = lerp(linearAlbedo, lerp(float3(0.03, 0.56, 0.78), float3(0.18, 0.92, 1.00), flameHeat), 0.28); }
        ipbrF0 = float3(0.032, 0.032, 0.032); ipbrR = 0.94;
        ipbrEmT = uint(clamp(round(lerp(11.0, 14.0, flameHeat)), 11.0, 14.0));
    } else if (blkClass >= 31u && blkClass <= 36u) {
        // 5. Polished Stone, Gems, Amethyst: clean satin dielectric
        float f0S = clamp(lerp(0.06, 0.13, smoothstep(0.04, 0.55, albLum)) * dielecGlossBoost, 0.04, 0.16);
        ipbrF0 = float3(f0S, f0S, f0S);
        ipbrR  = clamp((0.26 - albLum * 0.08) * rcp(max(dielecGlossBoost, 0.5)), 0.14, 0.34);
    } else if (blkClass == 54u || blkClass == 55u) {
        // Lit Copper Bulb (all 8 waxed/unwaxed variants) — native MERS metalness/roughness + emissive bulb window
        float effMetal = (metalness > 0.04) ? metalness : saturate(1.0 - smoothstep(0.55, 0.85, linearRoughness));
        float3 mF0     = clamp(lerp(float3(0.20, 0.20, 0.20), linearAlbedo * 0.88, 0.85) * metalReflBoost, float3(0.18, 0.18, 0.18), float3(0.88, 0.88, 0.88));
        float  mR      = clamp(lerp(0.26, linearRoughness, 0.55) * rcp(max(metalReflBoost, 0.5)), 0.14, 0.48);
        ipbrF0 = lerp(float3(0.045, 0.045, 0.045), mF0, effMetal);
        ipbrR  = lerp(clamp(linearRoughness, 0.48, 0.78), mR, effMetal);
        float3 absNw = abs(origWorldN);
        float3 fracP = frac(worldPos);
        float2 faceUv = (absNw.y > absNw.x && absNw.y > absNw.z) ? fracP.xz
                      : (absNw.x > absNw.z)                     ? fracP.zy
                                                                 : fracP.xy;
        bool inBulbWin = (faceUv.x >= 0.28 && faceUv.x <= 0.72 && faceUv.y >= 0.28 && faceUv.y <= 0.72);
        if (emissive > 0.04 || (inBulbWin && (emissive > 0.01 || blockLightRGB.r > 0.35))) {
            ipbrF0  = float3(0.032, 0.032, 0.032);
            ipbrR   = 0.62;
            ipbrEmT = (blkClass == 55u) ? 14u : 11u;
        }
    } else if ((blkClass >= 11u && blkClass <= 25u) || blkClass == 61u || blkClass == 62u || blkClass == 63u) {
        // Emitter blocks: trust native MERS emissive from gbuf0Uint16.x; only suppress lower wooden torch sticks (19u/20u)
        uint bEm = (blkClass <= 25u) ? (blkClass - 10u) : 12u;
        ipbrF0 = float3(0.032, 0.032, 0.032);
        ipbrR  = (bEm == 4u || bEm == 7u || bEm == 9u || bEm == 10u || blkClass == 62u) ? 0.94 : 0.62;
        if (blkClass == 13u && entityMask >= 0.5) {
            // w82: Ender Chest (ActorPrepass block entity) -> subtle mystical glow on teal eye & dark obsidian shell (keep silver latch metallic)
            bool isTealEye = (s.g > s.r + 0.08 && s.b > s.r + 0.04 && s.g > 0.25);
            if (isTealEye) {
                ipbrEmT = 7u;
            } else if (albLum < 0.16) {
                ipbrEmT = 2u;
            }
        } else if (blkClass == 61u && albLum > 0.06 && s.b > 0.10 && s.g > 0.10 && s.b >= s.r * 0.50) {
            // w82/w83: Beacon inner star core (split ID 61u, never collides with lava 25u!)
            ipbrEmT = 15u;
        } else if (blkClass == 63u && albLum > 0.42 && s.r > 0.72 && s.g > 0.65 && s.b > 0.58) {
            // v1.3 W3: End Rod white-lavender shaft glow (split ID 63u, never collides with lit furnace 18u!)
            ipbrEmT = 13u;
        } else if (blkClass == 12u && (s.r + s.b) > 0.55 && s.b > s.g * 1.10) {
            // v1.3 W3: Chorus Flower royal violet-magenta glow
            ipbrEmT = 11u;
        }
        if ((blkClass == 19u || blkClass == 20u) && frac(worldPos.y) <= 0.47 && emissive <= 0.04) {
            matFlags &= ~MAT_EMISSIVE_TIER_MASK;
            emissive = 0.0;
        }
    } else if (blkClass == 65u || blkClass == 66u) {
        // Shulker Box (65u: satin chitin shell) & Decorated Pot (66u: matte terracotta ceramic)
        ipbrF0 = float3(0.036, 0.036, 0.036);
        ipbrR  = (blkClass == 65u) ? 0.58 : 0.84;
    }
    // Exact hardware PSO-based Beacon Beam Inner Core detection (Phase 0 live-verified in Scenes 3, 4, 15):
    // MeshFallbackPrepass (S8 bit 0x80 captured pre-clear in mPreActorDepth) draws the inner opaque beacon beam core
    // with MERSUniforms (emissive==0, skyLight==1.0, full pure-white RGBM blockLightRGB==[1,1,1], vertical face normal).
    // Works identically for white and all 16 stained-glass dye colors, at any pitch/distance, with zero morphology hacks!
    bool isExactBeaconCore = isMeshFallbackPrepass && (emissive <= 0.01) && (rawSkyLight >= 0.90) &&
                             (min(blockLightRGB.r, min(blockLightRGB.g, blockLightRGB.b)) >= 0.90) &&
                             (abs(origWorldN.y) < 0.25);
    if (isExactBeaconCore) {
        ipbrEmT      = 15u;
        linearAlbedo = max(linearAlbedo, linearAlbedo * 1.15 + s * 0.14);
        ipbrF0       = float3(0.04, 0.04, 0.04);
        ipbrR        = 0.92;
    } else if (entityMask >= 0.5 && blkClass == 0u) {
        // Trust native Mojang MERS emissive channel (Endermen/Spider eyes, Blazes, Magma Cubes, Glow Squid, Warden, Allay)
        if (emissive > 0.035) {
            ipbrEmT = max(ipbrEmT, uint(clamp(round(emissive * 15.0), 2.0, 14.0)));
        }
    }
    if (ipbrEmT > 0u && (packPbrBlend < 0.75 || isExactBeaconCore)) {
        uint curT = matFlags & MAT_EMISSIVE_TIER_MASK;
        matFlags = (matFlags & ~MAT_EMISSIVE_TIER_MASK) | (max(curT, ipbrEmT) & MAT_EMISSIVE_TIER_MASK);
    }
    float3 rawF0    = lerp(float3(0.04, 0.04, 0.04), clamp(linearAlbedo, float3(0.04, 0.04, 0.04), float3(0.96, 0.96, 0.96)), metalness);
    float3 f0       = lerp(ipbrF0, rawF0, packPbrBlend);
    float  outRough = lerp(ipbrR, linearRoughness, packPbrBlend);
    if (emissive > 0.02 || isExactBeaconCore) { outRough = max(outRough, 0.30); }

    // Carry native skylight==15 (rawSkyLight >= 0.96) + native MERS subsurface (> 0.08) in colortex3.a
    // preserving exact disjoint bands: static [0.00/0.02/0.08/0.10], rail [0.25/0.33], actor [0.75/0.79]
    float outC3Alpha = entityMask;
    if (entityMask < 0.50 && rawSkyLight >= 0.96) {
        outC3Alpha += 0.08;
    }
    if (subsurface > 0.08 && !isFoliageMat) {
        outC3Alpha += (entityMask >= 0.50) ? 0.04 : 0.02;
    }

    g_DstC1[dstPx]    = float4(linearAlbedo, float(matFlags) / 255.0);
    g_DstC2[dstPx]    = float4(f0, outRough);
    g_DstC3[dstPx]    = float4(worldN, outC3Alpha);
    g_DstC4[dstPx]    = mv;
    g_DstDepth[dstPx] = depth;

    // Universal Encrypted-Pack Albedo Sampler (1/256th sparse pixels, 0 extra RTs, 0.00ms stall):
    // Accumulates live Mojang GPU-rendered sRGB for grass_block tops (blkClass==60) and foliage (blkClass==1)
    // so AES-encrypted Marketplace packs (e.g. Actions & Stuff on Realms) match 1:1 on distant LODs!
    if ((dstPx.x & 15u) == 0u && (dstPx.y & 15u) == 0u && entityMask < 0.5 && emissive <= 0.02) {
        if (blkClass == 60u && origWorldN.y > 0.85) {
            uint3 sRgb = uint3(round(saturate(c0.rgb) * 255.0));
            g_PackStats.InterlockedAdd(0u,  sRgb.r);
            g_PackStats.InterlockedAdd(4u,  sRgb.g);
            g_PackStats.InterlockedAdd(8u,  sRgb.b);
            g_PackStats.InterlockedAdd(12u, 1u);
        } else if (blkClass == 1u && (c0.r + c0.g + c0.b) > 0.15 && (c0.r + c0.g + c0.b) < 2.05 &&
                   c0.g >= c0.r * 0.80 && c0.g >= c0.b * 0.95) {
            // Filter out bright yellow/red/white flowers so the foliage sampler reflects true green leaf canopies
            uint3 sRgb = uint3(round(saturate(c0.rgb) * 255.0));
            g_PackStats.InterlockedAdd(16u, sRgb.r);
            g_PackStats.InterlockedAdd(20u, sRgb.g);
            g_PackStats.InterlockedAdd(24u, sRgb.b);
            g_PackStats.InterlockedAdd(28u, 1u);
        }
    }
}
