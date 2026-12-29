// VibrantPT Native-Res DXR Glass / Ice / Gel Composite (cs_6_5)
#include "texel_key.hlsli"
#include "dithertracer.hlsli"
#include "ray_helpers.hlsli"
#include "sky.hlsli"
#include "physical_atmosphere.hlsli"

float3 F_SchlickG(float cosT, float3 f0) { float x = saturate(1.0 - cosT); float x2 = x * x; return f0 + (1.0 - f0) * (x2 * x2 * x); }
float3 DecodeHitEmitG(uint f) {
    uint m = (f >> 8u) & 0xFFu;
    if (m == 15u) return float3(2.4, 3.3, 3.4); if (m == 16u) return float3(3.4, 1.9, 0.85);
    if (m == 17u) return float3(4.5, 1.8, 0.25); if (m == 18u) return float3(0.25, 2.8, 3.0);
    if (m == 19u) return float3(2.8, 0.45, 3.6); if (m == 20u) return float3(3.2, 0.15, 0.12);
    return 0.0;
}
float EvalProcTexelG(float3 wPos, float3 N) {
    uint face = DominantFaceIndex(N); int3 bp; float2 uv; FacePlaneCoords(wPos, face, bp, uv);
    int2 cell = clamp(int2(floor(uv * 16.0)), int2(0, 0), int2(15, 15));
    uint h = uint(bp.x * 73856093) ^ uint(bp.y * 19349663) ^ uint(bp.z * 83492791) ^ (face * 2654435761u) ^ (uint(cell.x) * 374761393u) ^ (uint(cell.y) * 668265263u);
    h = (h ^ (h >> 13u)) * 1274126177u;
    float g = float((h ^ (h >> 16u)) & 255u) * (1.0 / 255.0);
    float e = (cell.x == 0 || cell.x == 15 || cell.y == 0 || cell.y == 15) ? 0.93 : 1.0;
    return (0.90 + g * 0.20) * e;
}
float3 ProbeSharcG(float3 wPos, float3 N, out float outSkyVis) {
    float3 T = normalize(cross((abs(N.y) < 0.99) ? float3(0, 1, 0) : float3(1, 0, 0), N)); float3 B = cross(N, T);
    static const float2 kJ[2] = { float2(-0.14, -0.14), float2(0.14, 0.14) };
    float3 sum = 0.0; float skyS = 0.0; float w = 0.0;
    [unroll] for (uint i = 0u; i < 2u; ++i) {
        uint s = TexelCacheLookup(g_TexelCache, BuildTexelKeyFromWorld(wPos + T * kJ[i].x + B * kJ[i].y, N, 2u), g_TableMask, 6u);
        if (s != TEXEL_SLOT_INVALID && UnpackAge(g_TexelCache[s].age16_lastFrame16) > 0u) {
            sum += min(UnpackRGB9E5(g_TexelCache[s].historyRGB9E5), 5.0); skyS += UnpackSkyVis(g_TexelCache[s].age16_lastFrame16); w += 1.0;
        }
    }
    outSkyVis = (w > 0.0) ? (skyS * rcp(w)) : 0.0;
    float3 skyAmb = lerp(g_SkyHorizon.rgb * 0.10, g_SkyZenith.rgb * 0.18 + g_SkyHorizon.rgb * 0.10, saturate(N.y * 0.5 + 0.5)) * outSkyVis;
    return (w > 0.0) ? max(sum * rcp(w), skyAmb) : max(skyAmb, 0.004);
}
float3 ShadeHitG(float3 hitWorld, float3 hitN, float hitDist, out float outSkyVis, uint instFlags = 0u) {
    const bool isFoliage = IsFoliageMaterial(instFlags);
    uint shHits = 0u; float3 shSum = 0.0; float shSky = 0.0;
    float3 T = normalize(cross((abs(hitN.y) < 0.99) ? float3(0, 1, 0) : float3(1, 0, 0), hitN)); float3 B = cross(hitN, T);
    static const float2 kJ[2] = { float2(-0.12, -0.12), float2(0.12, 0.12) };
    if (!isFoliage) {
        [unroll] for (uint j = 0u; j < 2u; ++j) {
            uint s = TexelCacheLookup(g_TexelCache, BuildTexelKeyFromWorld(hitWorld + T * kJ[j].x + B * kJ[j].y, hitN, 2u), g_TableMask, 6u);
            if (s != TEXEL_SLOT_INVALID && UnpackAge(g_TexelCache[s].age16_lastFrame16) >= 2u) {
                shSum += min(UnpackRGB9E5(g_TexelCache[s].historyRGB9E5), 6.0); shSky += UnpackSkyVis(g_TexelCache[s].age16_lastFrame16); ++shHits;
            }
        }
        if (shHits > 0u) { float invH = rcp(float(shHits)); outSkyVis = shSky * invH; return shSum * invH + float3(0.012, 0.011, 0.010); }
    }
    float3 hitRel = (hitWorld - g_CameraPos.xyz) + (isFoliage ? (hitN * 0.08 + float3(0.0, 0.04, 0.0)) : (hitN * max(0.03, hitDist * 0.0012)));
    float3 irrad = 0.0; float sunVis = 0.0;
    if ((g_SunRadiance.r + g_SunRadiance.g + g_SunRadiance.b) > 1e-4) {
        float3 sunDir = normalize(g_SunDir.xyz);
        float  ndl    = isFoliage
            ? (max(dot(hitN, sunDir), 0.0) + max(-dot(hitN, sunDir), 0.0) * 0.28)
            : saturate(dot(hitN, sunDir));
        if (ndl > 0.001) {
            float cS = (g_SunRadiance.w < 0.0) ? g_BlocklightGroupScale1.w : g_BlocklightGroupScale1.z;
            sunVis = isFoliage
                ? TraceShadowVisibility(hitRel, sunDir, 0.04, 200.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, HasRealBlockAtlas())
                : TraceOpaqueShadowVisibility(hitRel, sunDir, 0.02, 200.0, RAY_MASK_OPAQUE | RAY_MASK_ENTITY);
            irrad += g_SunRadiance.rgb * (ndl * sunVis * cS);
        }
    }
    if (g_LightGridCellSize == 8u && g_LightGridIndexCount == 32768u && g_EmissiveLightCount > 0u) {
        int3 tc = int3(floor((hitWorld - float3(g_LightGridOrigin)) * 0.125));
        if (all(tc >= 0) && all(tc < int3(32, 32, 32))) {
            uint cBase = (uint(tc.z) * 1024u + uint(tc.y) * 32u + uint(tc.x)) * 256u;
            float3 blScale = g_BlocklightTint.rgb * g_BlocklightTint.w;
            uint bestId = 0xFFFFFFFFu; float bestSc = 0.004; float3 bestC = 0.0;
            uint nCell = min(g_LightGridIndices[cBase], 64u);
            [loop] for (uint k = 0u; k < nCell; ++k) {
                uint lSlot = g_LightGridIndices[cBase + 1u + k]; if (lSlot >= g_EmissiveLightCount) continue;
                EmissiveLight cl = g_EmissiveLights[lSlot]; if (cl.radius <= 0.0) continue;
                float3 toL = cl.position - hitWorld; float d2 = dot(toL, toL); if (d2 >= cl.radius * cl.radius) continue;
                float ndlRaw = dot(hitN, toL); if (ndlRaw <= 0.0) continue;
                float nl = saturate(ndlRaw * rsqrt(max(d2, 1e-6)));
                float r2 = d2 * rcp(max(cl.radius * cl.radius, 0.25)); float win = saturate(1.0 - r2 * r2);
                float3 c = (cl.radiance * blScale * GetBlocklightGroupScale(cl.blockTypeId)) * ((win * win) * rcp(d2 + 0.55) * nl);
                float sc = max(dot(c, float3(0.2126, 0.7152, 0.0722)), max(c.r, max(c.g, c.b)) * 0.42);
                if (sc > bestSc) { bestSc = sc; bestId = lSlot; bestC = c; }
            }
            if (bestId != 0xFFFFFFFFu) {
                EmissiveLight bl = g_EmissiveLights[bestId]; float3 toB = bl.position - hitWorld; float bDist = length(toB);
                float bVis = TraceEmitterBlockOpaqueVis(bl, hitRel, toB * rcp(max(bDist, 1e-5)), bDist, RAY_MASK_OPAQUE | RAY_MASK_ENTITY);
                irrad += bestC * bVis;
            }
        }
    }
    float pSky = 0.0; float3 sh = ProbeSharcG(hitWorld, isFoliage ? float3(0.0, 1.0, 0.0) : hitN, pSky);
    outSkyVis = max(pSky, sunVis);
    if (isFoliage) {
        float hSky = saturate(hitN.y * 0.5 + 0.5);
        float3 skyAmb = lerp(g_SkyHorizon.rgb * 0.10, g_SkyZenith.rgb * 0.16 + g_SkyHorizon.rgb * 0.10, hSky) * outSkyVis;
        return irrad + max(sh * 0.45, skyAmb) + float3(0.008, 0.008, 0.008);
    }
    return max(irrad + sh * 0.65, float3(0.005, 0.005, 0.006));
}
float3 ApplyFogG(float3 col, float3 worldPos, float dist, float skyVis) {
    uint dimId = uint(round(g_BiomeSkyHorizonTint.w));
    if (dimId == 1u) { float ds = max(g_BiomeFogParams.w, 0.25) * max(g_FogParams.y * 0.85, 0.25); return lerp(col, g_BiomeFogParams.rgb * 0.19, clamp(1.0 - exp(-max(dist - 9.0, 0.0) * 0.013 * ds), 0.0, 0.86)); }
    if (dimId == 2u) { float ds = max(g_BiomeFogParams.w, 0.25) * max(g_FogParams.y * 0.85, 0.25); return lerp(col, float3(0.0065, 0.0024, 0.0145), clamp(1.0 - exp(-max(dist - 14.0, 0.0) * 0.010 * ds), 0.0, 0.88)); }
    float outdoor = smoothstep(0.06, 0.32, skyVis); float3 viewDir = normalize(worldPos - g_CameraPos.xyz);
    float3 fogCol = EvaluateSkyNoCloudsEx(normalize(float3(viewDir.x, clamp(viewDir.y, 0.02, 0.35), viewDir.z)), 0.0, g_SkyCloudParams.y);
    float dayMidW = smoothstep(0.06, 0.35, g_SunRadiance.w);
    float3 bFogTint = g_BiomeFogParams.rgb * rcp(max(dot(g_BiomeFogParams.rgb, float3(0.2126, 0.7152, 0.0722)), 0.05));
    fogCol = lerp(fogCol, fogCol * bFogTint, 0.22 * dayMidW);
    float fogF = 0.0;
    const bool lodUnifiedFog = (g_ArtStyleC.x > 1.0);
    if (lodUnifiedFog && ((g_CacheFlags & (TEXEL_CACHE_FLAG_PHYSICAL_ATMO | TEXEL_CACHE_FLAG_VALLEY_MIST | TEXEL_CACHE_FLAG_ALPENGLOW)) != 0u)) {
        float fogStart   = max(g_ArtStyleC.z, 48.0);
        float aerialDens = ((g_CacheFlags & TEXEL_CACHE_FLAG_DIST_FOG) != 0u)
            ? (max(g_ArtStyleC.y, 0.0) * clamp(g_BiomeFogParams.w, 0.40, 1.80))
            : 0.0;
        float nm = saturate((-g_SunRadiance.w - 0.01) / 0.14);
        if (nm > 0.01) {
            float nmDens = max(aerialDens * 2.0, 0.0018);
            aerialDens   = lerp(aerialDens, max(aerialDens, nmDens * 0.55), nm);
            fogCol       = lerp(fogCol, float3(0.0150, 0.0275, 0.0425) * g_BiomeFogParams.rgb, 0.35 * nm);
        }
        return EvaluatePhysicalAtmosphere(
            col, g_CameraPos.xyz, worldPos, dist,
            fogCol, fogStart, aerialDens,
            normalize(g_SunDir.xyz), g_SunRadiance.w, g_SunRadiance.rgb, g_SkyZenith.rgb,
            saturate(g_SkyZenith.w), g_LodAtmoParams.y, g_LodAtmoParams.x, outdoor,
            (g_CacheFlags & TEXEL_CACHE_FLAG_PHYSICAL_ATMO) != 0u,
            (g_CacheFlags & TEXEL_CACHE_FLAG_VALLEY_MIST) != 0u,
            (g_CacheFlags & TEXEL_CACHE_FLAG_ALPENGLOW) != 0u
        );
    }
    if ((g_CacheFlags & TEXEL_CACHE_FLAG_DIST_FOG) != 0u) {
        float fogStart = max(g_FogParams.x, 24.0);
        if (lodUnifiedFog) {
            float aerialDens = max(g_ArtStyleC.y, 0.0) * clamp(g_BiomeFogParams.w, 0.40, 1.80);
            fogF = max(fogF, clamp(1.0 - exp(-max(dist - fogStart, 0.0) * aerialDens), 0.0, 0.90) * outdoor);
        } else {
            float df = smoothstep(fogStart, fogStart + 185.0, dist);
            fogF = max(fogF, df * df * saturate(g_FogParams.y * g_BiomeFogParams.w) * outdoor);
        }
    }
    if ((g_CacheFlags & TEXEL_CACHE_FLAG_GROUND_FOG) != 0u) { float hm = 1.0 - smoothstep(56.0, 56.0 + max(g_BiomeMistGradeParams.y * 2.5, 16.0), worldPos.y); float dm = smoothstep(max(g_FogParams.z, 8.0), max(g_FogParams.z, 8.0) + 96.0, dist); fogF = max(fogF, saturate(hm * dm * saturate(g_FogParams.w * max(g_BiomeMistGradeParams.x, 0.0) * 1.45) * outdoor)); }
    float nm = saturate((-g_SunRadiance.w - 0.01) / 0.14) * outdoor;
    if (nm > 0.01) {
        float af = 1.0 - saturate((worldPos.y - 63.0) / 60.0);
        float nmDens = lodUnifiedFog
            ? max(max(g_ArtStyleC.y, 0.0) * clamp(g_BiomeFogParams.w, 0.40, 1.80) * 2.0, 0.0018)
            : (0.0105 * (0.65 + 0.45 * saturate(g_FogParams.y * g_BiomeFogParams.w)));
        float ef = 1.0 - exp(-max(dist - 24.0, 0.0) * nmDens);
        fogF = max(fogF, saturate(ef * (0.24 + 0.76 * af * af) * (lodUnifiedFog ? 0.55 : 0.70)) * nm);
        fogCol = lerp(fogCol, float3(0.0150, 0.0275, 0.0425) * g_BiomeFogParams.rgb, 0.35 * nm);
    }
    return lerp(col, fogCol, saturate(fogF));
}
float3 ReconstructOutRelPosG(uint2 px, float depth) {
    float4 h = mul(float4(ScreenUvToNdc((float2(px) + 0.5) / float2(g_OutputSize)), depth, 1.0), g_InvViewProj);
    return h.xyz * ((abs(h.w) > 1e-6) ? rcp(h.w) : 1.0);
}
bool IsFarSkyDepthG(float d) {
    return (g_DepthInverted != 0u) ? (d <= 1e-5) : (d >= 0.99999);
}
float3 ReconstructFwdSurfaceNormalG(uint2 px, float3 relP, float3 rayDir, uint maskBits) {
    int2 maxPx = int2(g_OutputSize) - 1;
    int2 pI    = int2(px);
    bool hasL = false, hasR = false, hasU = false, hasD = false;
    float3 pL = relP, pR = relP, pU = relP, pD = relP;
    [unroll] for (int step = 1; step <= 2; ++step) {
        if (!hasL) {
            int2 nb = clamp(pI + int2(-step, 0), int2(0, 0), maxPx);
            if ((g_InTexelSlot.Load(int3(nb, 0)) & maskBits) != 0u) {
                float d = g_PrevVolumetric.Load(int3(nb, 0)).r;
                if (!IsFarSkyDepthG(d)) {
                    float3 r = ReconstructOutRelPosG(uint2(nb), d);
                    if (length(r - relP) < 0.35) { pL = r; hasL = true; }
                }
            }
        }
        if (!hasR) {
            int2 nb = clamp(pI + int2(step, 0), int2(0, 0), maxPx);
            if ((g_InTexelSlot.Load(int3(nb, 0)) & maskBits) != 0u) {
                float d = g_PrevVolumetric.Load(int3(nb, 0)).r;
                if (!IsFarSkyDepthG(d)) {
                    float3 r = ReconstructOutRelPosG(uint2(nb), d);
                    if (length(r - relP) < 0.35) { pR = r; hasR = true; }
                }
            }
        }
        if (!hasU) {
            int2 nb = clamp(pI + int2(0, -step), int2(0, 0), maxPx);
            if ((g_InTexelSlot.Load(int3(nb, 0)) & maskBits) != 0u) {
                float d = g_PrevVolumetric.Load(int3(nb, 0)).r;
                if (!IsFarSkyDepthG(d)) {
                    float3 r = ReconstructOutRelPosG(uint2(nb), d);
                    if (length(r - relP) < 0.35) { pU = r; hasU = true; }
                }
            }
        }
        if (!hasD) {
            int2 nb = clamp(pI + int2(0, step), int2(0, 0), maxPx);
            if ((g_InTexelSlot.Load(int3(nb, 0)) & maskBits) != 0u) {
                float d = g_PrevVolumetric.Load(int3(nb, 0)).r;
                if (!IsFarSkyDepthG(d)) {
                    float3 r = ReconstructOutRelPosG(uint2(nb), d);
                    if (length(r - relP) < 0.35) { pD = r; hasD = true; }
                }
            }
        }
    }
    float3 dX = (hasL && hasR) ? (pR - pL) : (hasR ? (pR - relP) : (hasL ? (relP - pL) : float3(0.0, 0.0, 0.0)));
    float3 dY = (hasU && hasD) ? (pD - pU) : (hasD ? (pD - relP) : (hasU ? (relP - pU) : float3(0.0, 0.0, 0.0)));
    float3 n  = cross(dX, dY);
    if (dot(n, n) > 1e-8) {
        n = normalize(n);
        return (dot(n, -rayDir) < 0.0) ? -n : n;
    }
    float3 flatV = float3(-rayDir.x, 0.0, -rayDir.z);
    return (dot(flatV, flatV) > 1e-4) ? normalize(flatV) : -rayDir;
}
float3 RelightForwardBannerOrSignG(
    uint2 px, float3 relP, float fwdDist, float3 rayDir, float3 fwdCol, bool isBanner, bool hasAtlas
) {
    float3 worldP   = g_CameraPos.xyz + relP;
    float3 bN       = ReconstructFwdSurfaceNormalG(px, relP, rayDir, 0x02u | 0x04u);
    float  bias     = max(0.04, fwdDist * 0.002);
    float3 rayOrig  = relP + bN * bias;
    uint   dimIdB   = uint(round(g_BiomeSkyHorizonTint.w));
    float  sunsetW  = g_SkyCloudParams.y;
    float  dayW     = smoothstep(-0.10, 0.25, g_SunRadiance.w);

    // 1. Real DXR Sun / Moon direct shadow + thin-cloth backlit transmission for banners
    float3 directIrr   = float3(0.0, 0.0, 0.0);
    float  frontSunVis = 0.0;
    float  backSunVis  = 0.0;
    float3 sunDir      = normalize(g_SunDir.xyz);
    float  ndlF        = saturate(dot(bN, sunDir));
    float  ndlB        = saturate(dot(-bN, sunDir));
    if (dimIdB == 0u && (g_SunRadiance.r + g_SunRadiance.g + g_SunRadiance.b) > 1e-4) {
        float cS = (g_SunRadiance.w < 0.0) ? g_BlocklightGroupScale1.w : g_BlocklightGroupScale1.z;
        if (ndlF > 0.005) {
            frontSunVis = TraceShadowVisibility(rayOrig, sunDir, 0.03, 200.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, hasAtlas);
            float cloudF = (frontSunVis > 0.05) ? EvaluateCloudShadowFactor(worldP, sunDir) : 1.0;
            directIrr += g_SunRadiance.rgb * (ndlF * frontSunVis * cloudF * cS);
        }
        if (isBanner && ndlB > 0.005) {
            float3 backOrig = relP - bN * bias;
            backSunVis = TraceShadowVisibility(backOrig, sunDir, 0.03, 200.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, hasAtlas);
            float cloudB = (backSunVis > 0.05) ? EvaluateCloudShadowFactor(worldP, sunDir) : 1.0;
            directIrr += g_SunRadiance.rgb * (ndlB * backSunVis * cloudB * cS * 0.20);
        }
    }

    // 2. 4-ray deterministic stratified hemisphere DXR sky + SHaRC indirect bounce (zero shimmer, real roof/pillar occlusion!)
    float3 bT = normalize(cross((abs(bN.y) < 0.99) ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), bN));
    float3 bB = cross(bN, bT);
    static const float3 kHemiDirs[4] = {
        float3( 0.54,  0.54, 0.645),
        float3(-0.54,  0.54, 0.645),
        float3( 0.54, -0.54, 0.645),
        float3(-0.54, -0.54, 0.645)
    };
    float3 giIrr    = float3(0.0, 0.0, 0.0);
    float  skyVis   = 0.0;
    float  giBounce = clamp(g_MaterialParams.w, 0.25, 2.0);
    [unroll] for (uint hi = 0u; hi < 4u; ++hi) {
        float3 hDir = normalize(bT * kHemiDirs[hi].x + bB * kHemiDirs[hi].y + bN * kHemiDirs[hi].z);
        HitInfo hHit;
        if (TraceClosestHit(rayOrig, hDir, 0.02, 24.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, hasAtlas, hHit)) {
            float  hSky = 0.0;
            float3 hW   = g_CameraPos.xyz + hHit.worldPos;
            float3 hAlb = hasAtlas ? hHit.albedo : (hHit.albedo * EvalProcTexelG(hW, hHit.worldNormal));
            float3 hIrr = ProbeSharcG(hW, hHit.worldNormal, hSky);
            giIrr += (hAlb * hIrr + DecodeHitEmitG(hHit.instanceFlags) * 0.28) * (giBounce * 0.25);
        } else {
            skyVis += 0.25;
            giIrr  += min(EvaluateSkyNoCloudsEx(hDir, 0.0, sunsetW), float3(10.0, 10.0, 10.0)) * 0.25;
        }
    }

    // 3. Real DXR g_EmissiveLights / g_LightGridIndices (top-4 emitters in cell, each shadow-tested)
    float3 emIrr = float3(0.0, 0.0, 0.0);
    if (g_LightGridCellSize == 8u && g_LightGridIndexCount == 32768u && g_EmissiveLightCount > 0u) {
        int3 tc = int3(floor((worldP - float3(g_LightGridOrigin)) * 0.125));
        if (all(tc >= 0) && all(tc < int3(32, 32, 32))) {
            uint   cBase   = (uint(tc.z) * 1024u + uint(tc.y) * 32u + uint(tc.x)) * 256u;
            float3 blScale = g_BlocklightTint.rgb * g_BlocklightTint.w;
            uint   nCell   = min(g_LightGridIndices[cBase], 64u);
            uint   topId[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
            float  topSc[4] = { 0.003, 0.003, 0.003, 0.003 };
            float3 topC[4]  = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
            [loop] for (uint k = 0u; k < nCell; ++k) {
                uint lSlot = g_LightGridIndices[cBase + 1u + k];
                if (lSlot >= g_EmissiveLightCount) continue;
                EmissiveLight cl = g_EmissiveLights[lSlot];
                if (cl.radius <= 0.0) continue;
                float3 toL = cl.position - worldP;
                float  d2  = dot(toL, toL);
                if (d2 >= cl.radius * cl.radius) continue;
                float  nlRaw   = dot(bN, toL) * rsqrt(max(d2, 1e-6));
                float  nlCloth = isBanner ? (saturate(nlRaw) + saturate(-nlRaw) * 0.16) : saturate(nlRaw);
                if (nlCloth <= 0.005) continue;
                float  r2  = d2 * rcp(max(cl.radius * cl.radius, 0.25));
                float  win = saturate(1.0 - r2 * r2);
                float3 c   = (cl.radiance * blScale * GetBlocklightGroupScale(cl.blockTypeId)) * ((win * win) * rcp(d2 + 0.55) * nlCloth);
                float  sc  = max(dot(c, float3(0.2126, 0.7152, 0.0722)), max(c.r, max(c.g, c.b)) * 0.42);
                if (sc > topSc[3]) {
                    uint ins = 3u;
                    if (sc > topSc[2]) { topSc[3] = topSc[2]; topId[3] = topId[2]; topC[3] = topC[2]; ins = 2u; }
                    if (sc > topSc[1]) { topSc[2] = topSc[1]; topId[2] = topId[1]; topC[2] = topC[1]; ins = 1u; }
                    if (sc > topSc[0]) { topSc[1] = topSc[0]; topId[1] = topId[0]; topC[1] = topC[0]; ins = 0u; }
                    topSc[ins] = sc; topId[ins] = lSlot; topC[ins] = c;
                }
            }
            [unroll] for (uint ti = 0u; ti < 4u; ++ti) {
                if (topId[ti] == 0xFFFFFFFFu) continue;
                EmissiveLight bl = g_EmissiveLights[topId[ti]];
                float3 toB  = bl.position - worldP;
                float  bDist = length(toB);
                float  bVis  = TraceEmitterBlockOpaqueVis(bl, rayOrig, toB * rcp(max(bDist, 1e-5)), bDist, RAY_MASK_OPAQUE | RAY_MASK_ENTITY);
                emIrr += topC[ti] * bVis;
            }
        }
    }

    // 4. Hue-preserving dye/pattern albedo recovery from Mojang's deterministic forward radiance (preExposure=1.0)
    float  mojSun = 0.50 * ndlF * frontSunVis * dayW;
    float  mojSky = lerp(0.20, 0.36, dayW) * max(skyVis, 0.45);
    float  mojBlk = min(dot(emIrr, float3(0.2126, 0.7152, 0.0722)) * 0.45, 0.90);
    float  mojRef = clamp(mojSun + mojSky + mojBlk, lerp(0.16, 0.28, dayW), 1.60);
    float3 rawAlb = fwdCol * rcp(mojRef);
    float  albPk  = max(rawAlb.r, max(rawAlb.g, rawAlb.b));
    float3 estAlb = (albPk > 0.88) ? (rawAlb * (0.88 * rcp(albPk))) : max(rawAlb, float3(0.015, 0.015, 0.015));

    float3 totalIrr  = directIrr + giIrr + emIrr;
    float3 litBanner = estAlb * max(totalIrr, float3(0.008, 0.008, 0.010));
    if (!isBanner) {
        // Glow-Ink Sign: preserve bright self-lit glowing ink text cleanly over DXR-relit sign board
        float fwdL     = dot(fwdCol, float3(0.2126, 0.7152, 0.0722));
        float glowInkW = smoothstep(mojRef * 1.15, mojRef * 2.10, fwdL);
        litBanner      = lerp(litBanner, max(litBanner, fwdCol * lerp(1.30, 0.85, dayW)), glowInkW);
    }
    return ApplyFogG(litBanner, worldP, fwdDist, max(skyVis, max(frontSunVis, backSunVis)));
}
[numthreads(8, 8, 1)]
void CSGlassComposite(uint3 dtid : SV_DispatchThreadID) {
    bool inBounds = (dtid.x < g_OutputSize.x && dtid.y < g_OutputSize.y);
    uint2 px = min(dtid.xy, g_OutputSize - 1u);
    uint hW = 0u, hH = 0u; g_Colortex3.GetDimensions(hW, hH);
    bool hasHandTex = (hW == g_OutputSize.x && hH == g_OutputSize.y);
    float handD = hasHandTex ? g_Colortex3.Load(int3(px, 0)).r : 1.0;
    bool isHand = hasHandTex && (handD > 1e-5 && handD < (1.0 - 1e-5));
    float4 curC7 = g_OutVolumetric[px];
    const bool isOpaqueCutoutMetal = (curC7.a > 0.37 && curC7.a <= 0.44);
    const bool isWaterOnly         = (curC7.a >= 0.05 && curC7.a <= 0.37);
    const bool isWaterOrMetal      = isOpaqueCutoutMetal || isWaterOnly;
    float opqDepth = g_Colortex2.Load(int3(px, 0)).r;
    bool  opqIsSky = IsFarSkyDepthG(opqDepth);
    float farZ     = (g_DepthInverted != 0u) ? 0.001 : 0.999;
    float3 opqRel  = ReconstructOutRelPosG(px, opqIsSky ? farZ : opqDepth);
    float3 rayDir  = normalize(opqRel);
    float  opqDist = opqIsSky ? 96.0 : min(length(opqRel), 96.0);
    float  stopDist = opqDist;
    if (isWaterOrMetal) {
        float transDepth = g_DepthTex0.Load(int3(px, 0)).r;
        bool  transIsSky = IsFarSkyDepthG(transDepth);
        if (!transIsSky) {
            float transDist = min(length(ReconstructOutRelPosG(px, transDepth)), 96.0);
            stopDist = min(opqDist, transDist);
        }
    }
    // w76: Remove jitter/noise-sensitive fwdDelta > 0.004 heuristic completely (zero blotches & flicker on clear glass & copper grates).
    float3 rawBehind   = inBounds ? g_OutColor0[px].rgb : 0.0;
    float3 behindCol   = (any(isnan(rawBehind)) || any(isinf(rawBehind))) ? 0.0 : clamp(rawBehind, 0.0, 64.0);
    float3 fwdCol      = inBounds ? max(g_Colortex1.Load(int3(px, 0)).rgb, 0.0) : 0.0;
    bool   hasAtlas    = HasRealBlockAtlas();

    // Exact hardware S8 DXR relighting for opaque forward block entities (0x02 ActorBannerForwardPBR, 0x04 GlowInkSign/MeshFallbackForwardPBR)
    // Replaces screen-space 12-tap ring with real DXR shadows, 4-ray hemisphere sky/SHaRC GI, and g_EmissiveLights!
    uint fwW = 0u, fwH = 0u; g_PrevVolumetric.GetDimensions(fwW, fwH);
    bool hasFwdDS = (fwW == g_OutputSize.x && fwH == g_OutputSize.y);
    uint fwdS8    = (inBounds && !isHand && hasFwdDS) ? g_InTexelSlot.Load(int3(px, 0)) : 0u;
    bool isBannerOrSign = ((fwdS8 & (0x02u | 0x04u)) != 0u);
    if (!WaveActiveAllTrue(!isBannerOrSign)) {
        if (isBannerOrSign) {
            float fwdD = g_PrevVolumetric.Load(int3(px, 0)).r;
            if (!IsFarSkyDepthG(fwdD)) {
                float3 fwdRel  = ReconstructOutRelPosG(px, fwdD);
                float  fwdDist = length(fwdRel);
                bool   isBanner = ((fwdS8 & 0x02u) != 0u);
                float3 litFwd  = RelightForwardBannerOrSignG(px, fwdRel, fwdDist, rayDir, fwdCol, isBanner, hasAtlas);
                litFwd = (any(isnan(litFwd)) || any(isinf(litFwd))) ? behindCol : clamp(litFwd, 0.0, 64.0);
                g_OutColor0[px] = float4(litFwd, 1.0);
                // Banner/sign passed hardware depth test against opaque+water -> clear stale water tag behind it
                if (isWaterOnly) {
                    g_OutVolumetric[px] = float4(0.0, 0.0, 0.0, 0.0);
                }
                behindCol = litFwd;
                opqDist   = min(opqDist, fwdDist);
                stopDist  = min(stopDist, fwdDist);
            }
        }
    }

    bool   canTraceGlass = inBounds && !isHand && (stopDist > 0.08);
    if (WaveActiveAllTrue(!canTraceGlass)) return;

    bool hitGlass = false; float hitT = 0.0; uint hitInst = 0u; uint hitPrim = 0u; float2 hitBary = 0.0;
    bool hitCutoutGrate = false; HitInfo grHit;
    if (canTraceGlass) {
        {
            RayDesc ray; ray.Origin = 0.0; ray.Direction = rayDir; ray.TMin = 0.02;
            ray.TMax = isWaterOrMetal ? max(stopDist - 0.015, 0.01) : min(stopDist + 0.06, 96.0);
            RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
            q.TraceRayInline(g_SceneTLAS, RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES, RAY_MASK_WATER, ray);
            uint qSteps = 0u;
            while (qSteps < 64u && q.Proceed()) {
                ++qSteps;
                if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
                    float2 candUv = FetchHitUV(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics());
                    if (candUv.x <= -0.5) q.CommitNonOpaqueTriangleHit();
                }
            }
            if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
                hitGlass = true; hitT = q.CommittedRayT(); hitInst = q.CommittedInstanceID();
                hitPrim = q.CommittedPrimitiveIndex(); hitBary = q.CommittedTriangleBarycentrics();
            }
        }
        if (!hitGlass && !isWaterOrMetal && curC7.a <= 0.10 && stopDist > 0.08) {
            // w74/w76: RenderChunkForwardPBR copper grates sit ONLY in Band 4 (uv.x >= 6144 or 12..13) in front of opaqueDepth;
            // trace unconditionally whenever not water/translucent so doors/trapdoors (Band 3: 4096..6143) are NEVER touched and bars NEVER blotch!
            RayDesc grRay; grRay.Origin = 0.0; grRay.Direction = rayDir; grRay.TMin = 0.02; grRay.TMax = min(stopDist - 0.005, 64.0);
            RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> grQ;
            grQ.TraceRayInline(g_SceneTLAS, RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES, RAY_MASK_CUTOUT, grRay);
            uint grSteps = 0u;
            while (grSteps < 64u && grQ.Proceed()) {
                ++grSteps;
                if (grQ.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
                    float  cT  = grQ.CandidateTriangleRayT();
                    float2 cUv = FetchHitUV(grQ.CandidateInstanceID(), grQ.CandidatePrimitiveIndex(), grQ.CandidateTriangleBarycentrics());
                    if (cUv.x >= 6143.5 || (cUv.x >= 11.5 && cUv.x <= 13.5)) {
                        if (EvalProceduralCutoutAlpha(cUv, g_CameraPos.xyz + rayDir * cT, hasAtlas) >= 0.5) {
                            grQ.CommitNonOpaqueTriangleHit();
                        }
                    }
                }
            }
            if (grQ.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
                float2 gUv; float3 gRawN;
                FetchHitTriangle(grQ.CommittedInstanceID(), grQ.CommittedPrimitiveIndex(), grQ.CommittedTriangleBarycentrics(), gUv, gRawN);
                grHit.valid         = true;
                grHit.t             = grQ.CommittedRayT();
                grHit.worldPos      = rayDir * grHit.t;
                grHit.worldNormal   = gRawN;
                uint gInstId        = grQ.CommittedInstanceID();
                uint gInstFlags     = g_InstanceMetadata[gInstId].instanceFlags;
                uint gMatId         = FetchHitMaterialId(gInstId, grQ.CommittedPrimitiveIndex());
                grHit.instanceFlags = (gInstFlags & 0xFFu) | ((gMatId & 0xFFu) << 8u);
                grHit.albedo        = GetMaterialFallbackAlbedo(gMatId, gInstFlags);
                hitCutoutGrate      = true;
            }
        }
    }
    if (WaveActiveAllTrue(!hitGlass && !hitCutoutGrate)) return;
    if (!hitGlass && !hitCutoutGrate) return;

    float skySteps = ((g_CacheFlags & TEXEL_CACHE_FLAG_STEPPED_SKY) != 0u) ? g_SkyCloudParams.x : 0.0;
    float sunsetW = g_SkyCloudParams.y, cloudSss = g_SkyCloudParams.w;
    uint reflQ = GetReflectionQuality();

    if (hitCutoutGrate) {
        float3 V   = -rayDir;
        float3 gN  = (dot(grHit.worldNormal, V) < 0.0) ? -grHit.worldNormal : grHit.worldNormal;
        float3 relPos = rayDir * grHit.t;
        float3 worldPos = g_CameraPos.xyz + relPos;
        float3 metalAlb = hasAtlas ? grHit.albedo : (grHit.albedo * EvalProcTexelG(worldPos, gN));
        float3 reflOriginRel, R; float ndotv;
        ComputeGlassReflFrameDT(worldPos, relPos, gN, V, 0.03, reflOriginRel, R, ndotv);
        float  patina      = smoothstep(0.02, 0.14, metalAlb.g - metalAlb.r) * smoothstep(0.01, 0.08, metalAlb.g - metalAlb.b * 0.90);
        float  copperMetal = lerp(0.74, 0.28, patina);
        float3 metalF0     = lerp(float3(0.045, 0.045, 0.045), clamp(metalAlb * 1.15, float3(0.20, 0.20, 0.20), float3(0.95, 0.95, 0.95)), copperMetal);
        float3 F           = F_SchlickG(ndotv, metalF0);
        float3 reflCol     = 0.0; float rSky = 0.0;
        if (reflQ > 0u && grHit.t < 48.0) {
            HitInfo rHit;
            if (TraceClosestHit(reflOriginRel, R, 0.01, 40.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, hasAtlas, rHit)) {
                if ((rHit.instanceFlags & 4u) != 0u) {
                    rHit.worldNormal = normalize(float3(-R.x, max(-R.y, 0.35), -R.z));
                }
                float3 rw = SnapHitWorldDT(g_CameraPos.xyz + rHit.worldPos, rHit.worldNormal);
                float3 rAlb = hasAtlas ? rHit.albedo : (rHit.albedo * EvalProcTexelG(rw, rHit.worldNormal));
                reflCol = rAlb * ShadeHitG(rw, rHit.worldNormal, length(rHit.worldPos), rSky, rHit.instanceFlags) + DecodeHitEmitG(rHit.instanceFlags);
            } else { reflCol = EvaluateSkyEx(R, true, skySteps, sunsetW, cloudSss); rSky = 0.90; }
        }
        float pSky = 0.0; float3 surfIrr = ShadeHitG(SnapHitWorldDT(worldPos + gN * 0.04, gN), gN, grHit.t, pSky);
        float3 solidC = metalAlb * max(surfIrr, float3(0.012, 0.012, 0.014)) * (1.0 - copperMetal * 0.25) + reflCol * (F * lerp(0.85, 0.22, patina));
        float3 grOut = ApplyFogG(solidC, worldPos, grHit.t, max(rSky, pSky));
        g_OutColor0[px] = float4((any(isnan(grOut)) || any(isinf(grOut))) ? behindCol : clamp(grOut, 0.0, 64.0), 1.0);
        g_OutVolumetric[px] = float4(gN * 0.5 + 0.5, 0.40);
        return;
    }

    float2 hitUv; float3 rawN; FetchHitTriangle(hitInst, hitPrim, hitBary, hitUv, rawN);
    uint tintId = (hitUv.x < -0.5) ? uint(round(-hitUv.x)) : 17u;
    if (tintId == 0u) return;

    // w72: Also reject any glass hit strictly behind a foreground RAY_MASK_CUTOUT solid bar/panel (zero cost on non-glass waves)
    if (TraceShadowVisibility(0.0, rayDir, 0.02, max(hitT - 0.02, 0.02), RAY_MASK_CUTOUT, hasAtlas) < 0.5) return;
    float3 relPos = rayDir * hitT; float3 worldPos = g_CameraPos.xyz + relPos;
    float3 V = -rayDir; float3 gN = (dot(rawN, V) < 0.0) ? -rawN : rawN;
    float3 reflOriginRel, R; float ndotv;
    ComputeGlassReflFrameDT(worldPos, relPos, gN, V, 0.008, reflOriginRel, R, ndotv);

    float glassReflMax = (reflQ >= 2u) ? 64.0 : ((reflQ == 1u) ? 44.0 : 0.0);
    float3 reflCol = 0.0; float rSky = 0.0;
    if (glassReflMax > 0.0 && hitT <= glassReflMax) {
        HitInfo rHit;
        if (TraceClosestHit(reflOriginRel, R, 0.005, glassReflMax, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT | RAY_MASK_ENTITY, hasAtlas, rHit)) {
            if ((rHit.instanceFlags & 4u) != 0u) {
                rHit.worldNormal = normalize(float3(-R.x, max(-R.y, 0.35), -R.z));
            }
            float3 rw = SnapHitWorldDT(g_CameraPos.xyz + rHit.worldPos, rHit.worldNormal);
            float3 rAlb = hasAtlas ? rHit.albedo : (rHit.albedo * EvalProcTexelG(rw, rHit.worldNormal));
            reflCol = rAlb * ShadeHitG(rw, rHit.worldNormal, length(rHit.worldPos), rSky, rHit.instanceFlags) + DecodeHitEmitG(rHit.instanceFlags);
        } else { reflCol = EvaluateSkyEx(R, true, skySteps, sunsetW, cloudSss); rSky = 0.90; }
    } else { reflCol = EvaluateSkyEx(R, true, skySteps, sunsetW, cloudSss); rSky = 0.90; }

    // w87: Sequential single-live-RayQuery Snell-refracted thickness & multi-pane stack probe (zero UAV read-write race)
    float  behindGap = max(opqDist - hitT, 0.0);
    float  glassThick = 0.125;
    float3 stackTint = float3(1.0, 1.0, 1.0);
    if (behindGap > 0.05) {
        float  ior     = (tintId >= 18u) ? 1.45 : 1.50;
        float3 refrDir = refract(rayDir, gN, 1.0 / ior);
        if (dot(refrDir, refrDir) < 1e-4) refrDir = rayDir;
        RayDesc tRay; tRay.Origin = relPos + refrDir * 0.03; tRay.Direction = refrDir; tRay.TMin = 0.01; tRay.TMax = min(max(behindGap - 0.02, 0.02), 3.5);
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> tQ;
        tQ.TraceRayInline(g_SceneTLAS, RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES, RAY_MASK_WATER, tRay);
        uint tSteps = 0u;
        while (tSteps < 16u && tQ.Proceed()) {
            ++tSteps;
            if (tQ.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
                float2 cUv2 = FetchHitUV(tQ.CandidateInstanceID(), tQ.CandidatePrimitiveIndex(), tQ.CandidateTriangleBarycentrics());
                if (cUv2.x <= -0.5) tQ.CommitNonOpaqueTriangleHit();
            }
        }
        if (tQ.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
            float t2 = tQ.CommittedRayT();
            glassThick = clamp(0.03 + t2, 0.125, 3.5);
            float2 uv2 = FetchHitUV(tQ.CommittedInstanceID(), tQ.CommittedPrimitiveIndex(), tQ.CommittedTriangleBarycentrics());
            uint tintId2 = (uv2.x < -0.5) ? uint(round(-uv2.x)) : 17u;
            if (tintId2 > 0u && tintId2 != tintId && tintId2 != 17u) {
                stackTint = lerp(float3(1.0, 1.0, 1.0), DecodeTransmissiveTint(tintId2), 0.52);
            }
        }
    }

    float pSky = 0.0; float3 pIrr = ShadeHitG(SnapHitWorldDT(worldPos, gN), gN, hitT, pSky);
    float transSkyVis = max(rSky, pSky);
    float3 tintCol = DecodeTransmissiveTint(tintId);
    float  thickOpt = saturate((glassThick - 0.125) * 0.55);
    // Neutral physical dielectric Fresnel + subtle internal back-face reflection on thick blocks
    float3 glassF0 = (tintId == 17u) ? float3(0.055, 0.055, 0.055) : float3(0.058, 0.058, 0.058);
    float3 F = F_SchlickG(ndotv, glassF0);
    float3 F2 = saturate(F + (1.0 - F) * F * (0.28 * thickOpt));
    // Pure 16x16 texel-snapped outer frame border (never diff Mojang forward vs DXR HDR, which caused full-pane haze)
    uint faceIdx = DominantFaceIndex(gN); int3 bpG; float2 uvG; FacePlaneCoords(worldPos - gN * 0.01, faceIdx, bpG, uvG);
    int2 cellG = clamp(int2(floor(uvG * 16.0)), int2(0, 0), int2(15, 15));
    bool isEdge = (cellG.x == 0 || cellG.x == 15 || cellG.y == 0 || cellG.y == 15);
    bool isStreak = (tintId == 17u) && ((cellG.x == 2 && cellG.y == 13) || (cellG.x == 3 && cellG.y == 12) || (cellG.x == 12 && cellG.y == 3));
    float borderW = isEdge ? 0.44 : (isStreak ? 0.18 : 0.0);
    (void)fwdCol;

    float3 radiance = behindCol;
    float3 glassTransRgb = float3(1.0, 1.0, 1.0);
    if (tintId >= 18u) {
        float bodyA = saturate((0.68 + 0.16 * thickOpt) * g_MaterialParams.z);
        float3 gelTint = lerp(1.0, saturate(tintCol * 1.12 + 0.08), saturate(bodyA * 0.78)) * stackTint;
        float3 litBody = tintCol * pIrr;
        float3 transMix = lerp(behindCol * gelTint, litBody, bodyA * 0.58) + litBody * (0.10 * (1.0 - bodyA * 0.58));
        glassTransRgb = gelTint * (1.0 - bodyA * 0.58) * (1.0 - F2 * 0.55);
        radiance = ApplyFogG(transMix * (1.0 - F2 * 0.55) + reflCol * (F2 * 0.55), worldPos, hitT, transSkyVis);
    } else if (tintId == 17u) {
        // Crystal-clear glass interior + Beer-Lambert thick-block depth tint + subtle 1-texel border
        float3 clearAbsorb = exp(-float3(0.08, 0.03, 0.02) * max(glassThick - 0.125, 0.0)) * stackTint;
        float3 fCol = float3(0.84, 0.88, 0.92) * (pIrr * 0.78 + float3(0.012, 0.014, 0.018));
        float  bMix = borderW * saturate(g_MaterialParams.z);
        float3 gBody = lerp(behindCol * clearAbsorb, fCol, bMix);
        float3 Fg = saturate(F2 * 1.05);
        glassTransRgb = clearAbsorb * (1.0 - bMix) * (1.0 - Fg);
        radiance = ApplyFogG(gBody * (1.0 - Fg) + reflCol * Fg, worldPos, hitT, transSkyVis);
    } else if (tintId == 16u) {
        // Tinted / black stained glass: clean neutral smoked Beer-Lambert transmission + crisp neutral reflection
        float tOpac = saturate((0.58 + 0.22 * thickOpt) * g_MaterialParams.z);
        float3 smokeTint = lerp(1.0, float3(0.28, 0.28, 0.31), tOpac) * stackTint;
        float3 tBody = behindCol * smokeTint;
        float3 fCol = float3(0.16, 0.16, 0.19) * (pIrr * 0.75 + float3(0.006, 0.006, 0.008));
        float  eMix = isEdge ? 0.42 : 0.0;
        float3 gBody = lerp(tBody, fCol, eMix);
        glassTransRgb = smokeTint * (1.0 - eMix) * (1.0 - F2);
        radiance = ApplyFogG(gBody * (1.0 - F2) + reflCol * F2, worldPos, hitT, transSkyVis);
    } else {
        // 15 stained-glass colors + ice: physical Beer-Lambert colored transmission + multi-pane stack + crisp border
        float gOpac = saturate((0.42 + 0.24 * thickOpt) * g_MaterialParams.z);
        float3 beerTint = exp(-(1.0 - saturate(tintCol * 0.92 + 0.06)) * (0.75 + 0.85 * thickOpt) * gOpac);
        float3 sTint = lerp(float3(1.0, 1.0, 1.0), saturate(tintCol * 1.08 + 0.06), gOpac * 0.55) * beerTint * stackTint;
        float3 tBody = behindCol * sTint + tintCol * pIrr * (gOpac * 0.12);
        float3 fCol = tintCol * (pIrr * 0.82 + float3(0.008, 0.010, 0.014));
        float  eMix = isEdge ? 0.38 : 0.0;
        float3 gBody = lerp(tBody, fCol, eMix);
        glassTransRgb = sTint * (1.0 - eMix) * (1.0 - F2);
        radiance = ApplyFogG(gBody * (1.0 - F2) + reflCol * F2, worldPos, hitT, transSkyVis);
    }
    g_OutColor0[px] = float4((any(isnan(radiance)) || any(isinf(radiance))) ? behindCol : clamp(radiance, 0.0, 64.0), 1.0);
    // Pack exact physical Beer-Lambert transmittance RGB into g_Color7.rgb so CSFinalPost composites
    // distant BedrockLODs cleanly *behind* stained/clear glass instead of overwriting glass windows!
    g_OutVolumetric[px] = float4(saturate(glassTransRgb), 0.75);
}
