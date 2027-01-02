// ============================================================================
// VibrantPT Phase 5C — Simple Mode World-Space Entity Relighting + Translucent Composite
// Shader Model: cs_6_5
// Entry Points:
//   - CSSimpleEntityRelight     (1x MSAA simpleColor / simpleDepth)
//   - CSSimpleEntityRelightMsaa (2x/4x/8x MSAA simpleColor / simpleDepth)
//
// Runs after FinalPostPass in Simple Mode (Phase 5C) directly onto mRdOutputLdr (u0).
// For every pixel where Mojang's Simple-mode entity/block-entity/item/particle is
// closer than our GPU-driven terrain (or in front of sky/BedrockLOD):
//   1. Reconstructs exact world position from mojangZ + g_InvViewProj (Reverse-Z).
//   2. Reconstructs edge-aware geometric normal from 4-neighbor depth taps.
//   3. Shades using DXR 1.1 direct sun shadow (TraceOpaqueShadowVisibility),
//      world-space SHaRC GI (SampleWorldCacheProbe), nearby g_EmissiveLights
//      (g_LightGridIndices), and ApplyOutdoorFog, then applies AgX tonemapping.
//   4. Alpha-composites translucent Mojang pixels (e.g. glass blocks on item frames)
//      over the path-traced background in mRdOutputLdr so zero X-ray void holes occur.
//
// Bindings (reuses TexelCache shared root signature, zero ABI changes):
//   t0  : g_SceneTLAS
//   t1  : simpleColor (Texture2D<float4> or Texture2DMS<float4>)
//   t2  : sf.DepthD32fResource() (Reverse-Z terrain depth, R32_FLOAT)
//   t3  : dstRevZ flag texture (width > 1 => mojangDepth is Reverse-Z; 1x1 => Standard-Z)
//   t5  : simpleDepth (Texture2D<float> or Texture2DMS<float>)
//   u0  : mRdOutputLdr (R8G8B8A8_UNORM UAV, read-modify-write)
//   u6  : g_TexelCache (SHaRC GI)
// ============================================================================

#include "composite_shared.hlsli"

Texture2DMS<float4> g_SimpleColorMs : register(t1, space0);
Texture2DMS<float>  g_SimpleDepthMs : register(t5, space0);

float3 ToneMapAgXEntity(float3 color) {
    float3 col = max(color, float3(0.0, 0.0, 0.0)) * 0.78;
    const float3x3 agxMat = float3x3(
        0.84247906, 0.04232824, 0.04237565,
        0.07843360, 0.87846864, 0.07843360,
        0.07922375, 0.07916613, 0.87914297
    );
    const float3x3 agxInv = float3x3(
        1.19687900, -0.05289685, -0.05297163,
        -0.09802088, 1.15190313, -0.09804345,
        -0.09902974, -0.09896118, 1.15107367
    );
    col = mul(col, agxMat);
    col = clamp(log2(max(col, 1e-5)), -12.47393, 4.026069);
    col = (col + 12.47393) / 16.5;
    float3 x2 = col * col;
    float3 x4 = x2 * x2;
    col = + 15.5 * x4 * x2 - 40.14 * x4 * col + 31.96 * x4 - 6.868 * x2 * col + 0.4298 * x2 + 0.1191 * col - 0.00232;
    col = mul(col, agxInv);
    return saturate(col);
}

float3 ReconstructEntityRelPos(int2 px, uint2 outSize, float mojangZ, bool dstRevZ) {
    float  revZ = dstRevZ ? mojangZ : (1.0 - mojangZ);
    float2 uv   = (float2(px) + 0.5) * rcp(float2(outSize));
    float2 ndc  = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 relH = mul(float4(ndc, revZ, 1.0), g_InvViewProj);
    return relH.xyz * rcp(max(abs(relH.w), 1e-6)) * ((relH.w < 0.0) ? -1.0 : 1.0);
}

float3 SampleEntitySharcProbe(float3 probeWorld, float3 N, out float outSkyVis) {
    float3 sum = 0.0; float skySum = 0.0, wSum = 0.0;
    // 1. Sample wall/surface-aligned SHaRC directly at the entity face & room-side air first (fixes top-row wall chests)
    float3 pFace[3] = { probeWorld, probeWorld + N * 0.35, probeWorld + float3(0.0, -0.35, 0.0) };
    [unroll]
    for (uint j = 0u; j < 3u; ++j) {
        uint s = TexelCacheLookup(g_TexelCache, BuildTexelKeyFromWorld(pFace[j], N, 2u), g_TableMask, 8u);
        if (s != TEXEL_SLOT_INVALID && UnpackAge(g_TexelCache[s].age16_lastFrame16) > 0u) {
            sum += UnpackRGB9E5(g_TexelCache[s].historyRGB9E5) * 1.5;
            skySum += UnpackSkyVis(g_TexelCache[s].age16_lastFrame16) * 1.5;
            wSum += 1.5;
        }
    }
    int3 baseBlk = int3(floor(probeWorld + N * 0.5));
    static const int3 kOffs[6] = { int3(0,-2,0), int3(0,-1,0), int3(1,-1,0), int3(-1,-1,0), int3(0,-1,1), int3(0,-1,-1) };
    [loop]
    for (uint i = 0u; i < 6u; ++i) {
        int3 bp = baseBlk + kOffs[i];
        uint s = TexelCacheLookup(g_TexelCache, MakeTexelKey(bp, 2u, uint2(2u, 2u), 2u), g_TableMask, 8u);
        if (s != TEXEL_SLOT_INVALID && UnpackAge(g_TexelCache[s].age16_lastFrame16) > 0u) {
            sum += UnpackRGB9E5(g_TexelCache[s].historyRGB9E5);
            skySum += UnpackSkyVis(g_TexelCache[s].age16_lastFrame16);
            wSum += 1.0;
        }
    }
    if (wSum > 0.0) {
        outSkyVis = skySum * rcp(wSum);
        return (sum * rcp(wSum)) * (0.78 + 0.22 * saturate(N.y * 0.5 + 0.5));
    }
    outSkyVis = 0.35;
    return lerp(g_SkyHorizon.rgb * 0.16, g_SkyZenith.rgb * 0.32 + g_SkyHorizon.rgb * 0.16, saturate(N.y * 0.5 + 0.5));
}

void RelightSimpleEntityPixel(
    int2   px,
    uint2  outSize,
    float4 rawEnt,
    float  mojangZ,
    float  mojangZPx,
    float  mojangZNx,
    float  mojangZPy,
    float  mojangZNy
) {
    uint flagW, flagH;
    g_Colortex3.GetDimensions(flagW, flagH);
    bool dstRevZ = (flagW > 1u);

    bool mojangIsSky = dstRevZ ? (mojangZ <= 1.0e-5) : (mojangZ >= 0.99999);
    if (mojangIsSky) {
        return;
    }

    // Compare against GPU-driven OPAQUE terrain + unified actor Reverse-Z depth (g_Colortex2.r)
    // so simpleColor entities (item-frame items, banners, signs) behind glass/water are NEVER cut off!
    uint depW, depH;
    g_Colortex2.GetDimensions(depW, depH);
    float2 uv    = (float2(px) + 0.5) * rcp(float2(outSize));
    int2   depPx = clamp(int2(floor(uv * float2(max(depW, 1u), max(depH, 1u)))), int2(0, 0), int2(max(depW, 1u) - 1u, max(depH, 1u) - 1u));
    float  revZ  = g_Colortex2.Load(int3(depPx, 0)).r;

    if (revZ > 1e-7) {
        // Tight 0.08% bias so 1-texel wall-mounted signs/banners/item-frame items stay cleanly in front of walls
        float revBiased    = saturate(revZ * 1.0008 + 5.0e-7);
        float ourZ         = dstRevZ ? revBiased : (1.0 - revBiased);
        bool  mojangCloser = dstRevZ ? (mojangZ > ourZ) : (mojangZ < ourZ);
        if (!mojangCloser) {
            return;
        }
    }

    // Check whether a translucent surface (glass/water/portal in g_Colortex4 / g_PrevVolumetric / g_CurrVolumetricSrv)
    // sits strictly IN FRONT of this entity so we composite the entity cleanly BEHIND the glass tint & reflection.
    float  transRevZ     = g_Colortex4.Load(int3(depPx, 0)).r;
    float  ourTransZ     = dstRevZ ? transRevZ : (1.0 - transRevZ);
    bool   behindTrans   = (transRevZ > 1e-7) && (dstRevZ ? (transRevZ > mojangZ + 1.0e-5) : (ourTransZ < mojangZ - 1.0e-5));
    float4 transC6       = float4(0.0, 0.0, 0.0, 0.0);
    float4 transC7       = float4(0.0, 0.0, 0.0, 0.0);
    if (behindTrans) {
        uint tcW, tcH;
        g_CurrVolumetricSrv.GetDimensions(tcW, tcH);
        if (tcW > 1u && tcH > 1u) {
            int2 tcPx = clamp(int2(floor(uv * float2(tcW, tcH))), int2(0, 0), int2(tcW - 1u, tcH - 1u));
            transC6   = g_PrevVolumetric.Load(int3(tcPx, 0));
            transC7   = g_CurrVolumetricSrv.Load(int3(tcPx, 0));
        }
        if (transC7.a < 0.05) {
            behindTrans = false;
        }
    }

    // Reconstruct world position & edge-aware geometric normal
    float3 relPos   = ReconstructEntityRelPos(px, outSize, mojangZ, dstRevZ);
    float  distToCam = length(relPos);
    float3 V        = (distToCam > 1e-4) ? (-relPos * rcp(distToCam)) : float3(0.0, 0.0, 1.0);
    float3 worldPos = g_CameraPos.xyz + relPos;

    float3 relPx = ReconstructEntityRelPos(min(px + int2(1, 0), int2(outSize) - 1), outSize, mojangZPx, dstRevZ);
    float3 relNx = ReconstructEntityRelPos(max(px - int2(1, 0), int2(0, 0)),       outSize, mojangZNx, dstRevZ);
    float3 relPy = ReconstructEntityRelPos(min(px + int2(0, 1), int2(outSize) - 1), outSize, mojangZPy, dstRevZ);
    float3 relNy = ReconstructEntityRelPos(max(px - int2(0, 1), int2(0, 0)),       outSize, mojangZNy, dstRevZ);

    float3 dPdx = (abs(mojangZPx - mojangZ) <= abs(mojangZNx - mojangZ)) ? (relPx - relPos) : (relPos - relNx);
    float3 dPdy = (abs(mojangZPy - mojangZ) <= abs(mojangZNy - mojangZ)) ? (relPy - relPos) : (relPos - relNy);
    float  maxEdge = max(0.18, distToCam * 0.025);
    bool   edgeGap = (dot(dPdx, dPdx) > maxEdge * maxEdge) || (dot(dPdy, dPdy) > maxEdge * maxEdge);
    float3 nRaw = cross(dPdy, dPdx);
    float  nLenSq = dot(nRaw, nRaw);
    float3 N = (!edgeGap && nLenSq > 1e-10) ? (nRaw * rsqrt(nLenSq)) : normalize(float3(V.x, 0.35, V.z));
    if (dot(N, V) < 0.0) {
        N = -N;
    }

    float3 entLinear = max(SrgbToLinear(rawEnt.rgb), float3(0.008, 0.008, 0.008));
    uint   dimId     = uint(round(g_BiomeSkyHorizonTint.w));
    float3 sunDir    = normalize(g_SunDir.xyz);
    float  cScale    = (g_SunRadiance.w < 0.0) ? g_BlocklightGroupScale1.w : g_BlocklightGroupScale1.z;
    float3 blScale   = max(g_BlocklightTint.rgb, float3(0.0, 0.0, 0.0)) * max(g_BlocklightTint.w, 0.0);

    float3 irrad  = float3(0.0, 0.0, 0.0);
    float  skyVis = 0.0;

    if (distToCam < 0.45) {
        // First-person held item / hand: shade cleanly at camera position (matches composite.hlsl isHand)
        float  skyVisUp = 0.0;
        float3 shIrr    = SampleEntitySharcProbe(g_CameraPos.xyz, N, skyVis);
        float3 shUp     = SampleEntitySharcProbe(g_CameraPos.xyz, float3(0.0, 1.0, 0.0), skyVisUp);
        float  effSkyV  = max(skyVis, skyVisUp);
        float  sunVisH  = ((dimId == 0u) && (g_SunRadiance.r + g_SunRadiance.g + g_SunRadiance.b) > 1e-4)
                          ? TraceOpaqueShadowVisibility(float3(0.0, 0.0, 0.0), sunDir, 0.35, 96.0, RAY_MASK_OPAQUE)
                          : 0.0;
        float  hemiSky  = max(effSkyV, sunVisH * 0.85);
        float3 skyAmb   = lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, saturate(N.y * 0.5 + 0.5)) * (0.42 * hemiSky);
        irrad           = max(shIrr, shUp * 0.72) + skyAmb + float3(0.06, 0.06, 0.07);
        if (sunVisH > 0.01 && dimId == 0u) {
            float ndotlH = saturate(dot(N, sunDir) * 0.75 + 0.25);
            irrad += g_SunRadiance.rgb * (ndotlH * sunVisH * cScale * 0.85);
        }
        if (g_LightGridCellSize == 8u && g_LightGridIndexCount == 32768u && g_EmissiveLightCount > 0u) {
            int3 htc = int3(floor((g_CameraPos.xyz - float3(g_LightGridOrigin)) * 0.125));
            if (all(htc >= 0) && all(htc < int3(32, 32, 32))) {
                uint hcBase = (uint(htc.z) * 1024u + uint(htc.y) * 32u + uint(htc.x)) * 256u;
                uint hnCell = min(g_LightGridIndices[hcBase], 8u);
                [loop] for (uint hk = 0u; hk < hnCell; ++hk) {
                    uint hs = g_LightGridIndices[hcBase + 1u + hk];
                    if (hs >= g_EmissiveLightCount) continue;
                    EmissiveLight hl = g_EmissiveLights[hs];
                    if (hl.radius <= 0.0) continue;
                    float3 hToL = hl.position - g_CameraPos.xyz;
                    float  hd2  = dot(hToL, hToL);
                    if (hd2 < hl.radius * hl.radius) {
                        float hFall = rcp(hd2 + 1.25) * saturate(1.0 - sqrt(hd2) * rcp(max(hl.radius, 0.5)));
                        irrad += hl.radiance * blScale * (hFall * 0.32);
                    }
                }
            }
        }
    } else {
        // World-space entity (mobs, Happy Ghasts, chests, shulkers, banners, signs, item-frame items)
        // Clear expanded 14/16 chest BLAS proxies so storage-hall chests never self-occlude local hall lights.
        float3 rayOrigin = relPos + N * max(0.095, distToCam * 0.003);
        float  sunVis    = 0.0;
        if (dimId == 0u && (g_SunRadiance.r + g_SunRadiance.g + g_SunRadiance.b) > 1e-4) {
            float ndotl = saturate(dot(N, sunDir) * 0.85 + 0.15);
            sunVis = TraceOpaqueShadowVisibility(rayOrigin, sunDir, 0.02, 256.0, RAY_MASK_OPAQUE | RAY_MASK_CUTOUT);
            irrad += g_SunRadiance.rgb * (ndotl * sunVis * cScale);
        }

        float3 shIrr  = SampleEntitySharcProbe(worldPos + N * 0.15, N, skyVis);
        skyVis        = max(skyVis, sunVis * 0.75);
        float3 skyAmb = lerp(g_SkyHorizon.rgb * 0.12, g_SkyZenith.rgb * 0.24 + g_SkyHorizon.rgb * 0.12, saturate(N.y * 0.5 + 0.5)) * skyVis;
        float3 ambIrr = max(shIrr * 0.85, skyAmb) + float3(0.012, 0.012, 0.014);

        // Short-range DXR contact AO (0.65m): grounds mobs, chests, beds, and shulkers onto floors/walls
        if (distToCam < 32.0) {
            float3 dDown = normalize(N + float3(0.0, -0.65, 0.0));
            float3 sideA = cross(N, (abs(N.y) < 0.95) ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0));
            float3 dSide = normalize(N + normalize(sideA) * 0.45);
            float  v0    = TraceOpaqueShadowVisibility(rayOrigin, dDown, 0.02, 0.65, RAY_MASK_OPAQUE);
            float  v1    = TraceOpaqueShadowVisibility(rayOrigin, dSide, 0.02, 0.65, RAY_MASK_OPAQUE);
            float  contactVis = 0.5 * (v0 + v1);
            ambIrr *= lerp(0.72, 1.0, contactVis);
        }
        irrad += ambIrr;

        // Top-2 nearby local emissive lights from light grid (zero extra bounce rays)
        if (g_LightGridCellSize == 8u && g_LightGridIndexCount == 32768u && g_EmissiveLightCount > 0u) {
            int3 tc = int3(floor((worldPos - float3(g_LightGridOrigin)) * 0.125));
            if (all(tc >= 0) && all(tc < int3(32, 32, 32))) {
                uint cBase = (uint(tc.z) * 1024u + uint(tc.y) * 32u + uint(tc.x)) * 256u;
                uint nCell = min(g_LightGridIndices[cBase], 20u);
                uint   bestId[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
                float  bestSc[2] = { 0.0, 0.0 };
                float3 bestC[2]  = { float3(0,0,0), float3(0,0,0) };
                [loop] for (uint k = 0u; k < nCell; ++k) {
                    uint lSlot = g_LightGridIndices[cBase + 1u + k];
                    if (lSlot >= g_EmissiveLightCount) continue;
                    EmissiveLight cl = g_EmissiveLights[lSlot];
                    if (cl.radius <= 0.0) continue;
                    float3 toL = cl.position - worldPos;
                    float  d2  = dot(toL, toL);
                    if (d2 >= cl.radius * cl.radius) continue;
                    float nl  = saturate(dot(N, toL * rsqrt(max(d2, 1e-6))) * 0.75 + 0.25);
                    float r2  = d2 * rcp(max(cl.radius * cl.radius, 0.25));
                    float win = saturate(1.0 - r2 * r2);
                    float3 c  = (cl.radiance * blScale * GetBlocklightGroupScale(cl.blockTypeId)) * ((win * win) * rcp(d2 + 0.55) * nl);
                    float sc  = dot(c, float3(0.2126, 0.7152, 0.0722));
                    uint minI = (bestSc[1] < bestSc[0]) ? 1u : 0u;
                    if (sc > bestSc[minI]) {
                        bestSc[minI] = sc;
                        bestId[minI] = lSlot;
                        bestC[minI]  = c;
                    }
                }
                [unroll] for (uint bi = 0u; bi < 2u; ++bi) {
                    if (bestId[bi] == 0xFFFFFFFFu) continue;
                    EmissiveLight cl = g_EmissiveLights[bestId[bi]];
                    float3 toL = cl.position - worldPos;
                    float  d   = length(toL);
                    float  vis = TraceEmitterBlockOpaqueVis(cl, rayOrigin, toL * rcp(max(d, 1e-5)), d, RAY_MASK_OPAQUE);
                    irrad += bestC[bi] * vis;
                }
            }
        }
    }

    // Preserve self-emissive Mojang forward pixels (beacon beam cores & halos, ender-chest particles, translucent additive particles)
    float maxC = max(rawEnt.r, max(rawEnt.g, rawEnt.b));
    float minC = min(rawEnt.r, min(rawEnt.g, rawEnt.b));
    float alpha = saturate(rawEnt.a);
    bool isSkyBeaconCore   = (revZ <= 1e-7) && (distToCam > 4.0) && (maxC > 0.88) && (minC > 0.82 || (maxC - minC) > 0.30);
    bool isSelfEmissiveFwd = (alpha < 0.92) || isSkyBeaconCore || (maxC > 0.85 && (maxC - minC) > 0.35 && alpha < 0.98);

    float3 srgb;
    if (isSelfEmissiveFwd) {
        srgb = saturate(rawEnt.rgb);
    } else {
        // Normalize out Mojang's flat ~0.65 ambient baseline so relit entities match path-traced terrain brightness 1:1
        float3 hdrCol = (entLinear * 1.35) * irrad;
        if (distToCam >= 0.45) {
            hdrCol = ApplyOutdoorFog(hdrCol, worldPos, distToCam, skyVis);
        }
        srgb = pow(max(ToneMapAgXEntity(hdrCol), 0.0), 1.04);
    }

    // Translucent Mojang forward pixels (e.g., glass blocks inside item frames, particles, beams) carry alpha < 0.98
    // when blended onto Mojang's cleared RT; alpha-composite them cleanly over our path-traced background.
    // When this entity sits BEHIND foreground glass/water/portals (behindTrans), tint and blend it underneath
    // the foreground translucent surface already rendered in g_OutColor0[px]!
    if (behindTrans || alpha < 0.98) {
        float3 bgLdr = g_OutColor0[px].rgb;
        if (alpha < 0.98) {
            srgb = lerp(bgLdr, srgb, alpha);
        }
        if (behindTrans) {
            float3 tAlbSrgb = pow(max(transC6.rgb, float3(0.01, 0.01, 0.01)), 1.0 / 2.2);
            if (transC7.a > 0.88) {
                // Behind Nether portal
                srgb = lerp(srgb * 0.60, bgLdr, 0.62);
            } else if (transC7.a <= 0.37) {
                // Behind water
                srgb = lerp(srgb * float3(0.75, 0.90, 0.96), bgLdr, 0.34);
            } else if (transC6.a < 0.20) {
                // Behind clear glass pane: keep entity crystal clear with subtle glass reflection
                srgb = lerp(srgb, bgLdr, 0.14);
            } else {
                // Behind stained glass / tinted glass / ice / gel
                float3 tTint = lerp(float3(1.0, 1.0, 1.0), saturate(tAlbSrgb * 1.25 + 0.12), saturate(transC6.a * 0.72));
                srgb = lerp(srgb * tTint, bgLdr, saturate(transC6.a * 0.32 + 0.12));
            }
        }
    }

    g_OutColor0[px] = float4(saturate(srgb), 1.0);
}

[numthreads(8, 8, 1)]
void CSSimpleEntityRelight(uint3 dtid : SV_DispatchThreadID) {
    uint outW, outH;
    g_OutColor0.GetDimensions(outW, outH);
    if (dtid.x >= outW || dtid.y >= outH) return;

    int2  px  = int2(dtid.xy);
    int2  mx  = int2(outW - 1u, outH - 1u);
    float z   = g_DepthTex0.Load(int3(px, 0));
    float zPx = g_DepthTex0.Load(int3(min(px + int2(1, 0), mx), 0));
    float zNx = g_DepthTex0.Load(int3(max(px - int2(1, 0), int2(0, 0)), 0));
    float zPy = g_DepthTex0.Load(int3(min(px + int2(0, 1), mx), 0));
    float zNy = g_DepthTex0.Load(int3(max(px - int2(0, 1), int2(0, 0)), 0));
    float4 col = g_Colortex1.Load(int3(px, 0));

    RelightSimpleEntityPixel(px, uint2(outW, outH), col, z, zPx, zNx, zPy, zNy);
}

[numthreads(8, 8, 1)]
void CSSimpleEntityRelightMsaa(uint3 dtid : SV_DispatchThreadID) {
    uint outW, outH;
    g_OutColor0.GetDimensions(outW, outH);
    if (dtid.x >= outW || dtid.y >= outH) return;

    int2  px  = int2(dtid.xy);
    int2  mx  = int2(outW - 1u, outH - 1u);
    float z   = g_SimpleDepthMs.Load(px, 0);
    float zPx = g_SimpleDepthMs.Load(min(px + int2(1, 0), mx), 0);
    float zNx = g_SimpleDepthMs.Load(max(px - int2(1, 0), int2(0, 0)), 0);
    float zPy = g_SimpleDepthMs.Load(min(px + int2(0, 1), mx), 0);
    float zNy = g_SimpleDepthMs.Load(max(px - int2(0, 1), int2(0, 0)), 0);
    float4 col = g_SimpleColorMs.Load(px, 0);

    RelightSimpleEntityPixel(px, uint2(outW, outH), col, z, zPx, zNx, zPy, zNy);
}
