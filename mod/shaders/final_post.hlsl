// VibrantPT Stage D: Native HLSL Post-Processing Compute Shader (Phase 1 Decoupling)
// Replaces RenderDragon's final.fsh with a live-tunable cs_6_5 compute pass reading colortex5 HDR + native G-buffers
// and writing the final AgX-graded, bloomed, 8-bit dithered sRGB output back into colortex5.

#include "physical_atmosphere.hlsli"

static const uint MAT_EMISSIVE_TIER_MASK      = 0x0Fu;
static const uint MAT_FLAG_FOLIAGE_CUTOUT     = 0x10u;
static const uint MAT_FLAG_WATER_TRANSMISSIVE = 0x20u;
static const uint MAT_FLAG_FIRST_PERSON_HAND  = 0x40u;
static const uint MAT_FLAG_SKY_UNLIT          = 0x80u;

static const uint POST_FLAG_TEXEL_SNAP        = 1u << 0;
static const uint POST_FLAG_GEN_NORMALS       = 1u << 1;
static const uint POST_FLAG_BLOOM             = 1u << 2;
static const uint POST_FLAG_UNDERWATER_FX     = 1u << 3;
static const uint POST_FLAG_VERSION_BADGE     = 1u << 4;
static const uint FINAL_POST_FLAG_BAYER_CRUSH = 1u << 5;
static const uint POST_FLAG_D3D12_Y_DOWN        = 1u << 6;
static const uint POST_FLAG_HAS_FORWARD_HDR     = 1u << 7;
static const uint POST_FLAG_HAS_HAND_DEPTH      = 1u << 8;
static const uint POST_FLAG_HUE_SHIFT           = 1u << 13;
static const uint POST_FLAG_HAS_NATIVE_GBUF     = 1u << 22;
static const uint POST_FLAG_HAS_BEDROCK_LOD     = 1u << 23;
static const uint POST_FLAG_LOD_EDGE_DECONTAM   = 1u << 24;
static const uint POST_FLAG_PHYSICAL_ATMO       = 1u << 25;
static const uint POST_FLAG_VALLEY_MIST         = 1u << 26;
static const uint POST_FLAG_ALPENGLOW           = 1u << 27;
static const uint POST_FLAG_LOD_GODRAYS         = 1u << 28;
static const uint POST_FLAG_HAS_VOLUMETRIC      = 1u << 29;

cbuffer FinalPostCB : register(b0) {
    row_major float4x4 g_ViewProj;
    row_major float4x4 g_InvViewProj;
    float4             g_CamPos;          // xyz = world cameraPos, w = nearPlane
    float4             g_CamRight;        // xyz = cameraRight,     w = farPlane
    float4             g_CamUp;           // xyz = cameraUp,        w = frameTimeSec
    uint2              g_OutSize;
    uint2              g_GbufSize;
    uint               g_DepthInverted;
    uint               g_Flags;
    uint               g_BloomQuality;
    uint               g_DebugView;
    uint               g_EyeMedium;       // 0=Air, 1=Water, 2=Lava
    uint               g_DlssMode;        // 0=U, 1=P, 2=B, 3=Q, 4=D
    float              g_GenNormalMult;
    float              g_BloomStrength;
    float              g_Exposure;
    float              g_Saturation;
    float              g_UnderwaterFogDens;
    float              g_UnderwaterDistort;
    uint2              g_BloomQtrSize;
    uint2              g_BloomEighthSize;
    float4             g_BiomeGradeParams; // x=colorGradeTemp, y=colorGradeSat
    float4             g_PostGradeA;       // x=contrast, y=agxPunch, z=bloomThreshold, w=vignetteStrength
    float4             g_PostGradeB;       // x=shadowLift, y=highlightRolloff, z=underwaterTintStrength, w=bayerLevels
    float4             g_PostOpticsA;      // x=genNormSharpness, y=genNormCrevice, z=purkinjeStr, w=purkinjeThresh
    float4             g_PostOpticsB;      // x=heatShimmerStr, y=heatShimmerSpd, z=starGlareStr, w=starGlareThresh
    float4             g_PostGradeC;       // x=vibrance, y=lowerCurve, z=upperCurve, w=colorTint
    float4             g_PostGradeD;       // x=colorTemp, y=highlightDesat, z=toneMapMode, w=sunEl
    float4             g_PostArtA;         // x=hueShiftStr, y=biomeSplitToneStr, z=shadowHueRampStr, w=biomeTempSign
    float4             g_PostArtB;         // xyz=biomeShadowTint, w=ditherPenumbraStr
    float4             g_PostArtC;         // x=matAwareBevelStr, y=pixelHeatShimmerStr, z=hybridBloomCoreStr, w=reserved
    float4             g_LodParams;        // x=fadeStart, y=fadeEnd, z=maxLodDist, w=fogDensity
    float4             g_LodFogColor;      // rgb=fogColor, a=active(fogStart)
    float4             g_SunDirAndRain;    // xyz=unit sunDir, w=rainLevel
    float4             g_SunRadAndMist;    // rgb=sunRadiance, w=valleyMistStrength
    float4             g_SkyZenithAndHum;  // rgb=skyZenith, w=biomeHumidity
    float4             g_LodClipParams;    // x=clipOriginX, y=clipOriginZ, z=clipSizeBlocks, w=hasClipmap
    float4             g_LodShadowParams;  // x=shadowRadius, y=hasShadowMap, z=timeOfDayNorm, w=sunsetWarmth
};

Texture2D<float4> g_SrcColor5      : register(t0);
Texture2D<float4> g_Color0         : register(t1);
Texture2D<float4> g_Color1         : register(t2);
Texture2D<float4> g_Color2         : register(t3);
Texture2D<float4> g_Color3         : register(t4);
Texture2D<float2> g_Color4         : register(t5);
Texture2D<float4> g_Color6         : register(t6);
Texture2D<float4> g_Color7         : register(t7);
Texture2D<float>  g_Depth0         : register(t8);
Texture2D<float4> g_BloomTex       : register(t9);
Texture2D<float4> g_DlssSpecAlbedo : register(t10);
Texture2D<float>  g_HandDepth      : register(t11);
Texture2D<float4> g_SelOutlineSnap : register(t12);
Texture2D<float4> g_NativeAlbedo   : register(t13);
Texture2D<float>  g_NativeDepth    : register(t14);
Texture2D<float4> g_LodColor       : register(t15);
Texture2D<float>  g_LodDepth       : register(t16);
Texture2D<float>  g_LodHeightClip  : register(t17);
Texture2D<float>  g_LodShadowMap   : register(t18);
Texture2D<float4> g_VolumetricFog  : register(t19);

RWTexture2D<float4> g_OutColor5 : register(u0);

SamplerState g_LinearClamp : register(s0);
SamplerState g_PointClamp  : register(s1);

float Luminance(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 LinearToSrgb(float3 c) {
    c = max(c, float3(0.0, 0.0, 0.0));
    return select(c <= 0.0031308, c * 12.92, 1.055 * pow(c, 1.0 / 2.4) - 0.055);
}
float3 SrgbToLinearPost(float3 c) {
    c = max(c, 0.0);
    return select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4));
}
int2 UvToOutPx(float2 uvIn) {
    return clamp(int2(floor(uvIn * float2(g_OutSize))), int2(0, 0), int2(g_OutSize) - 1);
}

bool IsFarSkyDepth(float d) {
    return (g_DepthInverted != 0u) ? (d <= 1e-6) : (d >= 1.0 - 1e-6);
}

float3 ReconstructRelPos(float2 uv, float depth) {
    bool   yDown = (g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u;
    float2 ndc   = float2(uv.x * 2.0 - 1.0, yDown ? (1.0 - uv.y * 2.0) : (uv.y * 2.0 - 1.0));
    float4 relH  = mul(float4(ndc, depth, 1.0), g_InvViewProj);
    return relH.xyz * ((abs(relH.w) > 1e-6) ? rcp(relH.w) : 1.0);
}

float LinearizeDist(float depth) {
    float n = max(g_CamPos.w, 0.01);
    float f = max(g_CamRight.w, n + 1.0);
    if (g_DepthInverted != 0u) {
        return clamp((n * f) / max(n + depth * (f - n), 1e-4), 0.0, 240.0);
    }
    return clamp((n * f) / max(f - depth * (f - n), 1e-4), 0.0, 240.0);
}

int2 UvToGbufPx(float2 uvIn) {
    return clamp(int2(floor(uvIn * float2(g_GbufSize) + g_BiomeGradeParams.zw)), int2(0, 0), int2(g_GbufSize) - 1);
}
float2 GbufPxToUv(int2 gpIn) {
    return (float2(gpIn) + 0.5 - g_BiomeGradeParams.zw) / float2(g_GbufSize);
}

// Bilateral half-res foreground volumetric sun-haze lookup for BedrockLOD pixels (1:1 parity with native terrain/water!)
// Prefers sky-depth (tap.a > 100m) volumetric taps so foreground tree silhouettes never bleed dark shadows onto behind-tree LODs.
float3 SampleLodVolumetric(float2 uv, float lodDist) {
    if ((g_Flags & POST_FLAG_HAS_VOLUMETRIC) == 0u || g_GbufSize.x <= 1u || g_GbufSize.y <= 1u) {
        return float3(0.0, 0.0, 0.0);
    }
    uint2  halfSize = (g_GbufSize + 1u) >> 1u;
    int2   halfMax  = max(int2(halfSize) - 1, int2(0, 0));
    float2 hf       = uv * float2(halfSize) - 0.5;
    int2   b0       = clamp(int2(floor(hf)), int2(0, 0), halfMax);
    float2 f        = saturate(hf - float2(b0));
    float  effDist  = min(lodDist, 128.0);
    bool   wantSky  = (effDist > 96.0);
    float3 sum      = 0.0;
    float  wSum     = 0.0;
    float3 fbSum    = 0.0;
    float  fbWSum   = 0.0;
    [unroll] for (int dy = 0; dy <= 1; ++dy) {
        [unroll] for (int dx = 0; dx <= 1; ++dx) {
            int2   tc  = clamp(b0 + int2(dx, dy), int2(0, 0), halfMax);
            float4 tap = g_VolumetricFog.Load(int3(tc, 0));
            float  bw  = ((dx == 0) ? (1.0 - f.x) : f.x) * ((dy == 0) ? (1.0 - f.y) : f.y);
            float3 rgb = max(tap.rgb, 0.0);
            fbSum  += rgb * bw;
            fbWSum += bw;
            if (wantSky) {
                if (tap.a > 96.0) { sum += rgb * bw; wSum += bw; }
            } else {
                float dw = exp(-abs(tap.a - effDist) * rcp(max(effDist * 0.20, 2.0)));
                sum  += rgb * (bw * dw);
                wSum += (bw * dw);
            }
        }
    }
    if (wSum > 0.02) return sum * rcp(wSum);
    return (fbWSum > 0.02) ? (fbSum * rcp(fbWSum)) : float3(0.0, 0.0, 0.0);
}

// Directional Overworld horizon sky-fog color matching composite_shared.hlsli ApplyOutdoorFog (forward Mie sun aureole + zenith lift)
float3 EvalDirectionalLodFogColor(float3 baseFogCol, float3 rayDirP, uint dimIdP) {
    float3 fogCol = baseFogCol;
    if (dimIdP == 0u) {
        float sunEl = g_PostGradeD.w;
        float rain  = saturate(g_SunDirAndRain.w);
        if (sunEl > -0.05) {
            float cosS = saturate(dot(rayDirP, normalize(g_SunDirAndRain.xyz)));
            float mie  = pow(cosS, 4.0) * 0.45 + pow(cosS, 18.0) * 0.55;
            fogCol    += g_SunRadAndMist.rgb * (mie * 0.14 * smoothstep(-0.05, 0.08, sunEl) * (1.0 - 0.65 * rain));
        }
        float zenW = smoothstep(0.04, 0.42, rayDirP.y) * smoothstep(-0.08, 0.22, sunEl) * (1.0 - 0.55 * rain);
        fogCol = lerp(fogCol, max(g_SkyZenithAndHum.rgb, fogCol * 0.85), zenW * 0.22);
    }
    return max(fogCol, 0.0);
}

float3 ApplyTexelSnapAndNormalRelief(float2 uv, float3 hdrHere) {
    if (g_GbufSize.x <= 1u || g_GbufSize.y <= 1u) {
        return hdrHere;
    }

    int2   gSize  = int2(g_GbufSize);
    int2   herePx = UvToGbufPx(uv);
    float4 col1   = g_Color1.Load(int3(herePx, 0));
    float4 col2   = g_Color2.Load(int3(herePx, 0));
    float4 col3   = g_Color3.Load(int3(herePx, 0));
    float  depth  = g_Depth0.Load(int3(herePx, 0));

    uint packedFlags  = uint(round(col1.a * 255.0));
    uint emissiveTier = packedFlags & MAT_EMISSIVE_TIER_MASK;
    uint matFlags     = packedFlags & ~MAT_EMISSIVE_TIER_MASK;

    const uint kSkipFlags = MAT_FLAG_SKY_UNLIT | MAT_FLAG_FIRST_PERSON_HAND |
                            MAT_FLAG_FOLIAGE_CUTOUT | MAT_FLAG_WATER_TRANSMISSIVE;
    if (IsFarSkyDepth(depth) || emissiveTier > 0u || (matFlags & kSkipFlags) != 0u || col3.a > 0.5 ||
        (g_Color7.SampleLevel(g_PointClamp, uv, 0).a > 0.1)) {
        return hdrHere;
    }

    float nLenSq = dot(col3.rgb, col3.rgb);
    if (nLenSq < 1e-5) {
        return hdrHere;
    }
    float3 N    = col3.rgb * rsqrt(nLenSq);
    float3 absN = abs(N);
    if (max(absN.x, max(absN.y, absN.z)) <= 0.76) {
        return hdrHere;
    }
    float  isX  = step(absN.y, absN.x) * step(absN.z, absN.x);
    float  isY  = (1.0 - isX) * step(absN.z, absN.y);
    float  isZ  = 1.0 - isX - isY;
    float3 geoN = float3(isX * sign(N.x), isY * sign(N.y), isZ * sign(N.z));

    if ((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u) {
        float3 preFwd  = max(g_Color0.SampleLevel(g_LinearClamp, uv, 0).rgb, 0.0);
        float3 fwdDiff = abs(hdrHere - preFwd);
        float  relDiff = (fwdDiff.r + fwdDiff.g + fwdDiff.b) / max(preFwd.r + preFwd.g + preFwd.b + 0.05, 0.05);
        if (relDiff > 0.08) {
            return hdrHere;
        }
    }

    // v1.3 W6b: True native-4K albedo & depth reconstruction (zero 1080p->4K staircase on PT DLSS-RR)
    bool   hasNatGb    = (g_Flags & POST_FLAG_HAS_NATIVE_GBUF) != 0u;
    int2   hereOutPx   = UvToOutPx(uv);
    float  natDepthH   = hasNatGb ? g_NativeDepth.Load(int3(hereOutPx, 0)) : depth;
    float  linNatD     = LinearizeDist(natDepthH);
    float  linGbufD    = LinearizeDist(depth);
    bool   natSameSurf = hasNatGb && !IsFarSkyDepth(natDepthH) && (abs(linNatD - linGbufD) <= max(linGbufD * 0.03, 0.05));
    float3 natAlbHere  = natSameSurf ? clamp(SrgbToLinearPost(g_NativeAlbedo.Load(int3(hereOutPx, 0)).rgb), 0.03, 0.99) : clamp(col1.rgb, 0.03, 0.99);
    float3 feetPos;
    if (natSameSurf) {
        feetPos = ReconstructRelPos(uv, natDepthH);
    } else {
        float2 hereGbufUv  = (float2(herePx) + 0.5 - g_BiomeGradeParams.zw) / float2(g_GbufSize);
        float3 feetPosGbuf = ReconstructRelPos(hereGbufUv, depth);
        float3 rayDir4k    = normalize(ReconstructRelPos(uv, depth));
        float  rayDenom    = dot(rayDir4k, geoN);
        feetPos            = (abs(rayDenom) > 0.05) ? (rayDir4k * (dot(feetPosGbuf, geoN) / rayDenom)) : feetPosGbuf;
    }
    float  viewDist = length(feetPos);
    if (viewDist < 0.35) {
        return hdrHere;
    }
    float3 V        = -feetPos / viewDist;
    float2 outTexel = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));

    // 1. Motion-invariant 16x16 world-texel snap
    float3 baseHdr = hdrHere;
    float appliedSnapW = 0.0;
    if ((g_Flags & POST_FLAG_TEXEL_SNAP) != 0u && (((g_Flags & POST_FLAG_HAS_HAND_DEPTH) != 0u) || viewDist >= 0.85)) {
        float distFade   = 1.0 - smoothstep(48.0, 80.0, viewDist);
        float grazeFade  = smoothstep(0.03, 0.10, abs(dot(geoN, V)));
        float snapWeight = distFade * grazeFade;
        if (snapWeight > 0.01 && max(absN.x, max(absN.y, absN.z)) > 0.78) {
            float3 camFrac     = frac(g_CamPos.xyz);
            float3 pFrac       = camFrac + feetPos;
            float3 mask        = float3(1.0 - isX, 1.0 - isY, 1.0 - isZ);

            const float D      = 16.0;
            const float invD   = 1.0 / 16.0;
            float3 snappedFrac = (floor(pFrac * D) + 0.5) * invD;
            float3 delta       = (snappedFrac - pFrac) * mask;
            float  maxDisp     = 0.70710678 * invD;
            float  dispSq      = dot(delta, delta);
            float  over        = step(maxDisp * maxDisp, dispSq);
            float  clampScale  = lerp(1.0, maxDisp * rsqrt(max(dispSq, 1e-12)), over);
            float3 snappedFeet = feetPos + delta * clampScale;

            float4 snapClip = mul(float4(snappedFeet, 1.0), g_ViewProj);
            if (snapClip.w > 1e-4) {
                float2 snapNdc = snapClip.xy / snapClip.w;
                float2 snapUv  = float2(
                    snapNdc.x * 0.5 + 0.5,
                    ((g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u) ? (0.5 - snapNdc.y * 0.5) : (snapNdc.y * 0.5 + 0.5)
                );
                if (all(snapUv > 0.001) && all(snapUv < 0.999)) {
                    int2   snapGbufPx = clamp(int2(floor(snapUv * float2(g_GbufSize) + g_BiomeGradeParams.zw)), int2(0, 0), gSize - 1);
                    float4 col1Snap   = g_Color1.Load(int3(snapGbufPx, 0));
                    float4 col3Snap   = g_Color3.Load(int3(snapGbufPx, 0));
                    float  depthSnap  = g_Depth0.Load(int3(snapGbufPx, 0));

                    uint  packedSnap = uint(round(col1Snap.a * 255.0));
                    float nSnapLenSq = dot(col3Snap.rgb, col3Snap.rgb);
                    if ((packedSnap & MAT_EMISSIVE_TIER_MASK) == 0u &&
                        (packedSnap & kSkipFlags) == 0u &&
                        col3Snap.a <= 0.5 && nSnapLenSq >= 1e-5) {
                        float3 NSnap    = col3Snap.rgb * rsqrt(nSnapLenSq);
                        float3 absNSnap = abs(NSnap);
                        float  sIsX     = step(absNSnap.y, absNSnap.x) * step(absNSnap.z, absNSnap.x);
                        float  sIsY     = (1.0 - sIsX) * step(absNSnap.z, absNSnap.y);
                        float  sIsZ     = 1.0 - sIsX - sIsY;
                        float3 geoNSnap = float3(sIsX * sign(NSnap.x), sIsY * sign(NSnap.y), sIsZ * sign(NSnap.z));
                        if (max(absNSnap.x, max(absNSnap.y, absNSnap.z)) > 0.78 && dot(geoNSnap, geoN) >= 0.98) {
                            float2 snapGbufUv     = (float2(snapGbufPx) + 0.5 - g_BiomeGradeParams.zw) / float2(g_GbufSize);
                            float3 feetSnapGbuf   = ReconstructRelPos(snapGbufUv, depthSnap);
                            float3 rayDirSnap     = normalize(ReconstructRelPos(snapUv, depthSnap));
                            float  snapDenom      = dot(rayDirSnap, geoNSnap);
                            float3 feetSnapActual = (abs(snapDenom) > 0.05) ? (rayDirSnap * (dot(feetSnapGbuf, geoNSnap) / snapDenom)) : feetSnapGbuf;
                            float  planeErr       = abs(dot(feetSnapActual - feetPos, geoN));
                            float  centerErr      = length(feetSnapActual - snappedFeet);
                            if (planeErr <= 0.065 && centerErr <= 0.12) {
                                float  f0Max      = max(col2.r, max(col2.g, col2.b));
                                float  glossyMask = max(1.0 - smoothstep(0.24, 0.44, col2.a), smoothstep(0.14, 0.30, f0Max));
                                float3 albedoHere = natAlbHere;
                                float3 c5Center   = max(((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u ? g_Color0.SampleLevel(g_LinearClamp, snapUv, 0).rgb : g_SrcColor5.SampleLevel(g_LinearClamp, snapUv, 0).rgb), 0.0);
                                float3 albCenter  = natSameSurf ? clamp(SrgbToLinearPost(g_NativeAlbedo.Load(int3(UvToOutPx(snapUv), 0)).rgb), 0.03, 0.99) : max(col1Snap.rgb, 0.03);
                                float3 matteSum   = (c5Center * clamp(albedoHere / albCenter, 0.25, 4.0)) * 2.0;
                                float3 radSum     = c5Center * 2.0;
                                float  wSum       = 2.0;
                                static const float2 kDiag[4] = {
                                    float2(-0.85, -0.85), float2(0.85, -0.85), float2(-0.85, 0.85), float2(0.85, 0.85)
                                };
                                float snapLinD = LinearizeDist(depthSnap);
                                [unroll]
                                for (uint i = 0u; i < 4u; ++i) {
                                    float2 suv = clamp(snapUv + kDiag[i] * outTexel, 0.001, 0.999);
                                    int2   gp  = clamp(int2(floor(suv * float2(g_GbufSize) + g_BiomeGradeParams.zw)), int2(0, 0), gSize - 1);
                                    float  tapLinD = LinearizeDist(g_Depth0.Load(int3(gp, 0)));
                                    if (abs(tapLinD - snapLinD) <= max(snapLinD * 0.015, 0.02)) {
                                        float3 nt      = g_Color3.Load(int3(gp, 0)).rgb;
                                        float  ntLenSq = dot(nt, nt);
                                        if (ntLenSq > 1e-5 && dot(nt * rsqrt(ntLenSq), geoN) > 0.78) {
                                            float3 c5Tap  = max(((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u ? g_Color0.SampleLevel(g_LinearClamp, suv, 0).rgb : g_SrcColor5.SampleLevel(g_LinearClamp, suv, 0).rgb), 0.0);
                                            float3 albTap = natSameSurf ? clamp(SrgbToLinearPost(g_NativeAlbedo.Load(int3(UvToOutPx(suv), 0)).rgb), 0.03, 0.99) : max(g_Color1.Load(int3(gp, 0)).rgb, 0.03);
                                            matteSum += c5Tap * clamp(albedoHere / albTap, 0.25, 4.0);
                                            radSum   += c5Tap;
                                            wSum     += 1.0;
                                        }
                                    }
                                }
                                float3 snappedMatte  = matteSum / wSum;
                                float3 snappedGlossy = radSum / wSum;
                                float3 snappedHdr    = lerp(snappedMatte, snappedGlossy, glossyMask);

                                baseHdr = lerp(hdrHere, snappedHdr, snapWeight); appliedSnapW = snapWeight;
                            }
                        }
                    }
                }
            }
        }
    }

    if (natSameSurf && appliedSnapW < 0.99 && g_GbufSize.x < g_OutSize.x) {
        float  f0M = max(col2.r, max(col2.g, col2.b));
        float  glM = max(1.0 - smoothstep(0.24, 0.44, col2.a), smoothstep(0.14, 0.30, f0M));
        float3 r4k = clamp(natAlbHere * rcp(clamp(col1.rgb, 0.03, 0.99)), 0.58, 1.72);
        baseHdr    = lerp(baseHdr, baseHdr * r4k, (1.0 - appliedSnapW) * (1.0 - glM) * 0.72);
    }
    // 2. Native-Resolution Perceptual Extruded 16x16 Tiny-Block Bevel Normals + Crevice Depth (w39k-2 / w74: 32m cull)
    if ((g_Flags & POST_FLAG_GEN_NORMALS) != 0u && viewDist < 32.0) {
        float  gnFade     = 1.0 - smoothstep(16.0, 32.0, viewDist);
        float  multScale0 = clamp(g_GenNormalMult, 0.25, 2.5);
        float3 effN       = N;
        float  creviceMul = 1.0;
        if (gnFade > 0.01) {
            float3 camFracN = frac(g_CamPos.xyz);
            float3 pFracN   = camFracN + feetPos;
            float3 faceU    = (isY > 0.5) ? float3(1.0, 0.0, 0.0) : ((isX > 0.5) ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0));
            float3 faceV    = (isY > 0.5) ? float3(0.0, 0.0, 1.0) : float3(0.0, 1.0, 0.0);
            float2 subT     = frac(float2(dot(pFracN, faceU), dot(pFracN, faceV)) * 16.0);
            float  sharp       = saturate(g_PostOpticsA.x);
            float  crevice     = saturate(g_PostOpticsA.y);
            float  matSlopeMul = 1.0;
            // 1.2 W3b: Calibrated Material-Aware Extruded Bevels (safe bounds, zero black rim cracks around torches)
            if (g_PostArtC.x > 0.005) {
                float mRough = clamp(col2.a, 0.04, 1.0);
                float mF0    = max(col2.r, max(col2.g, col2.b));
                float hardW  = saturate(smoothstep(0.16, 0.36, mF0) + (1.0 - smoothstep(0.28, 0.56, mRough)) * 0.70);
                float softW  = smoothstep(0.68, 0.90, mRough) * (1.0 - smoothstep(0.08, 0.20, mF0));
                float maAmt  = saturate(g_PostArtC.x * 0.75);
                sharp        = clamp(sharp   + (hardW * 0.12 - softW * 0.22) * maAmt, 0.15, 0.88);
                crevice      = clamp(crevice + (hardW * 0.10 - softW * 0.22) * maAmt, 0.05, 0.65);
                matSlopeMul  = clamp(1.0 + (hardW * 0.14 - softW * 0.26) * maAmt, 0.72, 1.16);
            }
            float  edgeW    = lerp(0.46, 0.20, sharp);
            float  rimPU    = smoothstep(1.0 - edgeW, 1.0 - edgeW * 0.15, subT.x);
            float  rimNU    = smoothstep(edgeW, edgeW * 0.15, subT.x);
            float  rimPV    = smoothstep(1.0 - edgeW, 1.0 - edgeW * 0.15, subT.y);
            float  rimNV    = smoothstep(edgeW, edgeW * 0.15, subT.y);
            float  anyRim   = max(max(rimPU, rimNU), max(rimPV, rimNV));
            if (anyRim > 0.005) {
                // Perceptual sqrt(luma) height gives 3-5x crisper mid-gray stone/brick steps while ignoring flat concrete noise
                float  hC       = sqrt(max(Luminance(natAlbHere), 0.0));
                bool   yDownG   = (g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u;
                const float stW = 1.0 / 16.0;
                float3 nbAxes[4] = { faceU, -faceU, faceV, -faceV };
                float  nbRims[4] = { rimPU,  rimNU, rimPV,  rimNV };
                float3 procTan   = float3(0.0, 0.0, 0.0);
                float  crevAcc   = 0.0;
                float  slopeGain = lerp(0.85, 2.20, sharp) * (0.65 + 0.45 * multScale0) * matSlopeMul;
                [unroll]
                for (uint ni = 0u; ni < 4u; ++ni) {
                    if (nbRims[ni] <= 0.005) continue;
                    float4 nClip = mul(float4(feetPos + nbAxes[ni] * stW, 1.0), g_ViewProj);
                    if (nClip.w <= 1e-4) continue;
                    float2 nNdc = nClip.xy * rcp(nClip.w);
                    float2 nUv  = float2(nNdc.x * 0.5 + 0.5, yDownG ? (0.5 - nNdc.y * 0.5) : (nNdc.y * 0.5 + 0.5));
                    if (!all(nUv > 0.001) || !all(nUv < 0.999)) continue;
                    float3 nFeet; float hN;
                    if (natSameSurf) {
                        int2  nOp = UvToOutPx(nUv);
                        float nD4 = g_NativeDepth.Load(int3(nOp, 0));
                        nFeet     = ReconstructRelPos(nUv, nD4);
                        hN        = sqrt(max(Luminance(SrgbToLinearPost(g_NativeAlbedo.Load(int3(nOp, 0)).rgb)), 0.0));
                    } else {
                        int2   nGp     = UvToGbufPx(nUv);
                        float  nD      = g_Depth0.Load(int3(nGp, 0));
                        float2 nGbufUv = GbufPxToUv(nGp);
                        nFeet          = ReconstructRelPos(nGbufUv, nD);
                        hN             = sqrt(max(Luminance(g_Color1.Load(int3(nGp, 0)).rgb), 0.0));
                    }
                    if (abs(dot(nFeet - feetPos, geoN)) > 0.035) continue;
                    float  dh   = hC - hN;
                    float  stepMag = smoothstep(0.014, 0.090, abs(dh));
                    if (dh > 0.0) {
                        procTan += nbAxes[ni] * (nbRims[ni] * stepMag * slopeGain);
                    } else if (dh < 0.0) {
                        crevAcc += nbRims[ni] * stepMag;
                    }
                }
                effN = normalize(N + procTan);
                float minCrevice = (abs(geoN.y) < 0.35) ? 0.84 : 0.62;
                creviceMul = max(1.0 - saturate(crevAcc) * saturate(crevice * 0.44 * min(multScale0, 1.8) * gnFade), minCrevice);
            }
        }
        float3 dN       = effN - geoN * dot(effN, geoN);
        float  bevelMag = length(dN);
        baseHdr        *= creviceMul;
        if (bevelMag >= 0.008 && gnFade > 0.01) {
            float3 albHere = clamp(col1.rgb, 0.04, 0.99);
            float3 irrHere = max(baseHdr, 0.0) / albHere;
            float  lumHere = Luminance(irrHere);

            float3 tanR   = g_CamRight.xyz - geoN * dot(g_CamRight.xyz, geoN);
            float3 tanU   = g_CamUp.xyz    - geoN * dot(g_CamUp.xyz,    geoN);
            float  rLenSq = dot(tanR, tanR);
            float  uLenSq = dot(tanU, tanU);
            tanR = (rLenSq > 1e-5) ? (tanR * rsqrt(rLenSq)) : float3(0.0, 0.0, 0.0);
            tanU = (uLenSq > 1e-5) ? (tanU * rsqrt(uLenSq)) : float3(0.0, 0.0, 0.0);

            float3 lightTan = float3(0.0, 0.0, 0.0);
            float3 peakIrr  = irrHere;
            float  peakLum  = lumHere;
            static const float2 kDirs[4] = {
                float2(7.0, 0.0), float2(-7.0, 0.0), float2(0.0, 7.0), float2(0.0, -7.0)
            };
            bool yDown = (g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u;
            float3 kWorldDir[4] = { tanR, -tanR, yDown ? -tanU : tanU, yDown ? tanU : -tanU };

            [unroll]
            for (uint i = 0u; i < 4u; ++i) {
                float2 suv = clamp(uv + kDirs[i] * outTexel, 0.002, 0.998);
                int2   gp  = UvToGbufPx(suv);
                float  dT  = g_Depth0.Load(int3(gp, 0));
                if (abs(dT - depth) > 0.008) continue;
                float4 c3T = g_Color3.Load(int3(gp, 0));
                float  lT  = dot(c3T.rgb, c3T.rgb);
                if (lT < 1e-5 || c3T.a > 0.5) continue;
                if (dot(c3T.rgb * rsqrt(lT), geoN) < 0.72) continue;

                float4 c1T = g_Color1.Load(int3(gp, 0));
                uint   pfT = uint(round(c1T.a * 255.0));
                if ((pfT & kSkipFlags) != 0u) continue;

                float3 irrT = max(((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u ? g_Color0.SampleLevel(g_LinearClamp, suv, 0).rgb : g_SrcColor5.SampleLevel(g_LinearClamp, suv, 0).rgb), 0.0) / clamp(c1T.rgb, 0.04, 0.99);
                float  lIrr = Luminance(irrT);
                float  dLum = (lIrr - lumHere) / max(lumHere + lIrr * 0.35 + 0.10, 0.10);
                lightTan   += kWorldDir[i] * dLum;
                if (lIrr > peakLum) {
                    peakLum = lIrr;
                    peakIrr = irrT;
                }
            }

            float3 fallbackTan = (abs(geoN.y) < 0.5)
                ? float3(0.0, 1.0, 0.0)
                : normalize(float3(V.x, 0.0, V.z) + float3(1e-4, 0.0, 0.0));
            float  gradStr     = length(lightTan);
            // WO-020 noise-floor deadzone: sub-threshold DLSS-RR luminance gradients on flat concrete never steer the relight direction (no re-stipple)
            float  reliefGate  = smoothstep(0.04, 0.12, gradStr);
            float3 tanDir      = (gradStr > 1e-4)
                ? normalize(lerp(fallbackTan, lightTan / gradStr, reliefGate) + fallbackTan * (0.22 / (1.0 + gradStr * 5.0)))
                : fallbackTan;
            float3 L_eff       = normalize(geoN * 0.46 + tanDir * 0.89);

            float  multScale  = clamp(g_GenNormalMult, 0.25, 2.5);
            float  baseNdl    = max(dot(geoN, L_eff), 0.26);
            float  bevelNdl   = max(dot(effN, L_eff), 0.02);
            float  rawRatio   = bevelNdl * rcp(baseNdl);
            float  boostRatio = 1.0 + (rawRatio - 1.0) * (0.64 + 0.40 * multScale);
            float  minLambert = 0.54;
            float  lambertMod = clamp(boostRatio, minLambert, 1.58);

            float  strength   = saturate(0.78 * min(multScale, 1.8)) * gnFade;
            float  bevelMask  = smoothstep(0.008, 0.075, bevelMag);
            float3 outHdr     = baseHdr * lerp(1.0, lambertMod, saturate(strength * bevelMask));

            float rough = clamp(col2.a, 0.06, 0.96);
            // w47: Only glossy/metallic blocks (rough < 0.55) get specular bevel highlights; matte wood/stone/leaves stay crisp matte
            if (rough < 0.55 && bevelNdl > baseNdl) {
                float3 H         = normalize(V + L_eff);
                float  specExp   = lerp(52.0, 18.0, rough * 1.8);
                float  specDelta = max(pow(max(dot(effN, H), 0.0), specExp) - pow(max(dot(geoN, H), 0.0), specExp), 0.0);
                float3 f0        = max(col2.rgb, 0.040);
                float3 F         = f0 + (1.0 - f0) * pow(1.0 - max(dot(V, H), 0.0), 5.0);
                float  roughGain = (1.0 - smoothstep(0.18, 0.55, rough)) * 0.42;
                float3 specLight = lerp(irrHere, peakIrr, 0.45);
                outHdr += min(F * (specDelta * roughGain * 1.15 * strength * bevelMask) * specLight, 0.75);
            }
            return outHdr;
        }
    }

    return baseHdr;
}

static const float kBayer4x4D[16] = {
    0.0/16.0, 8.0/16.0, 2.0/16.0, 10.0/16.0, 12.0/16.0, 4.0/16.0, 14.0/16.0, 6.0/16.0,
    3.0/16.0, 11.0/16.0, 1.0/16.0, 9.0/16.0, 15.0/16.0, 7.0/16.0, 13.0/16.0, 5.0/16.0
};

// WO-020 Stage D: world-locked 16x16 Bayer lighting crush on the DEMODULATED clean irradiance, applied AFTER DLSS-RR.
// Skips sky, water/glass, emissives, entities/hand/foliage (and is never called for Debug View 2).
float3 ApplyStageDBayerCrush(float2 uv, float3 hdrHere) {
    if (g_GbufSize.x <= 1u || g_GbufSize.y <= 1u) return hdrHere;
    int2   gSize  = int2(g_GbufSize);
    int2   herePx = clamp(int2(floor(uv * float2(g_GbufSize) + g_BiomeGradeParams.zw)), int2(0, 0), gSize - 1);
    float4 col1   = g_Color1.Load(int3(herePx, 0));
    float4 col3   = g_Color3.Load(int3(herePx, 0));
    float  depth  = g_Depth0.Load(int3(herePx, 0));
    uint packedFlags  = uint(round(col1.a * 255.0));
    uint emissiveTier = packedFlags & MAT_EMISSIVE_TIER_MASK;
    uint matFlags     = packedFlags & ~MAT_EMISSIVE_TIER_MASK;
    const uint kSkip = MAT_FLAG_SKY_UNLIT | MAT_FLAG_FIRST_PERSON_HAND | MAT_FLAG_FOLIAGE_CUTOUT | MAT_FLAG_WATER_TRANSMISSIVE;
    if (IsFarSkyDepth(depth) || emissiveTier > 0u || (matFlags & kSkip) != 0u || col3.a > 0.5 ||
        (g_Color7.SampleLevel(g_PointClamp, uv, 0).a > 0.1)) {
        return hdrHere;
    }
    float nLenSq = dot(col3.rgb, col3.rgb);
    if (nLenSq < 1e-5) return hdrHere;
    float3 N    = col3.rgb * rsqrt(nLenSq);
    float3 absN = abs(N);
    if (max(absN.x, max(absN.y, absN.z)) <= 0.76) return hdrHere;
    uint   face = (absN.x >= absN.y && absN.x >= absN.z) ? ((N.x >= 0.0) ? 0u : 1u)
                : (absN.y >= absN.z)                     ? ((N.y >= 0.0) ? 2u : 3u)
                                                         : ((N.z >= 0.0) ? 4u : 5u);
    float3 fN   = (face == 0u) ? float3(1, 0, 0) : (face == 1u) ? float3(-1, 0, 0) : (face == 2u) ? float3(0, 1, 0)
                : (face == 3u) ? float3(0, -1, 0) : (face == 4u) ? float3(0, 0, 1) : float3(0, 0, -1);
    float2 hereGbufUv  = (float2(herePx) + 0.5 - g_BiomeGradeParams.zw) / float2(g_GbufSize);
    float3 feetPosGbuf = ReconstructRelPos(hereGbufUv, depth);
    float3 rayDir4k    = normalize(ReconstructRelPos(uv, depth));
    float  rayDenom    = dot(rayDir4k, fN);
    float3 feetPos     = (abs(rayDenom) > 0.05) ? (rayDir4k * (dot(feetPosGbuf, fN) / rayDenom)) : feetPosGbuf;
    float  viewDist    = length(feetPos);
    if (viewDist <= 1e-4) return hdrHere;
    float3 camInt  = floor(g_CamPos.xyz);
    float3 pFrac   = (g_CamPos.xyz - camInt) + feetPos - fN * 1e-3;
    int3   bp      = int3(camInt) + int3(floor(pFrac));
    float3 fp      = pFrac - floor(pFrac);
    float2 faceUv  = saturate((face <= 1u) ? fp.zy : ((face <= 3u) ? fp.xz : fp.xy));
    int2   cell    = clamp(int2(floor(faceUv * 16.0)), int2(0, 0), int2(15, 15));
    int2   bt      = (face <= 1u) ? int2(bp.z, bp.y) : ((face <= 3u) ? int2(bp.x, bp.z) : int2(bp.x, bp.y));
    uint2  biWorld  = uint2(bt * 16 + cell) & 3u;
    // Use native output pixel grid (never coarse DLSS g_GbufSize!) so distant dither stays crisp 1px without chunky checkerboards
    uint2  biScreen = uint2(floor(uv * float2(max(g_OutSize, uint2(1u, 1u))))) & 3u;
    float  bWorld   = kBayer4x4D[(biWorld.y << 2u) | biWorld.x];
    float  bScreen  = kBayer4x4D[(biScreen.y << 2u) | biScreen.x];
    float  bVal     = lerp(bWorld, bScreen, smoothstep(14.0, 28.0, viewDist));

    bool   hasNatB = (g_Flags & POST_FLAG_HAS_NATIVE_GBUF) != 0u;
    float  natDB   = hasNatB ? g_NativeDepth.Load(int3(UvToOutPx(uv), 0)) : depth;
    bool   okNatB  = hasNatB && !IsFarSkyDepth(natDB) && (abs(LinearizeDist(natDB) - LinearizeDist(depth)) <= max(LinearizeDist(depth) * 0.03, 0.05));
    if (okNatB) feetPos = ReconstructRelPos(uv, natDB);
    float3 alb     = okNatB ? clamp(SrgbToLinearPost(g_NativeAlbedo.Load(int3(UvToOutPx(uv), 0)).rgb), 0.03, 0.99) : clamp(col1.rgb, 0.03, 0.99);
    float3 irr    = max(hdrHere, 0.0) / alb;
    float  luma   = Luminance(irr);
    if (luma <= 1e-5) return hdrHere;
    float  darkLo   = 0.015;
    float  darkHi   = 0.100;
    float  darkFade = smoothstep(darkLo, darkHi, luma);
    if (darkFade <= 0.001) return hdrHere;
    float  r  = luma * rcp(1.0 + luma);
    float  lv = max(g_PostGradeB.w, 3.0);
    float  p  = pow(r, 0.45);
    float  d  = (bVal - 0.5) * rcp(lv);
    float  q  = min(pow(floor(saturate(p + d) * lv + 0.5) * rcp(lv), 1.0 / 0.45), 0.995);
    float  lq = q * rcp(max(1.0 - q, 0.005));
    // Taper screen-space Bayer strength smoothly with distance & bright sunrise/aerial haze so mid-range buildings/hills stay clean
    float  distTaper = 1.0 - 0.70 * smoothstep(28.0, 96.0, viewDist);
    float  hazeAtten = 1.0 - 0.55 * smoothstep(0.42, 0.84, p) * smoothstep(18.0, 68.0, viewDist);
    return lerp(hdrHere, hdrHere * (lq * rcp(luma)), darkFade * distTaper * hazeAtten);
}

[numthreads(8, 8, 1)]
void CSBloomPrefilter(uint3 tid : SV_DispatchThreadID) {
    uint2 px = tid.xy;
    if (px.x >= g_BloomQtrSize.x || px.y >= g_BloomQtrSize.y) {
        return;
    }
    float2 uv       = (float2(px) + 0.5) * rcp(max(float2(g_BloomQtrSize), float2(1.0, 1.0)));
    float2 srcTexel = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));

    float skyProbeLum = 0.0;
    if (WaveIsFirstLane()) {
        float skyProbeV = ((g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u) ? 0.12 : 0.88;
        [unroll]
        for (uint p = 0u; p < 4u; ++p) {
            float2 puv = float2(0.20 + float(p) * 0.20, skyProbeV);
            skyProbeLum += Luminance(max(g_SrcColor5.SampleLevel(g_LinearClamp, puv, 0).rgb, 0.0));
        }
        skyProbeLum *= 0.25;
    }
    skyProbeLum = WaveReadLaneFirst(skyProbeLum);
    float nightBloomFogW = 1.0 - smoothstep(0.035, 0.14, skyProbeLum);

    float tapD    = g_Depth0.SampleLevel(g_PointClamp, uv, 0);
    float tapDist = IsFarSkyDepth(tapD) ? 240.0 : LinearizeDist(tapD);
    float distMist = 0.0;
    if (nightBloomFogW > 0.01) {
        float b1      = 1.0 - exp(-tapDist * 0.02);
        float b2      = b1 * b1;
        distMist      = b2 * b2 * nightBloomFogW;
    }

    static const float2 kBox[4] = {
        float2(-1.0, -1.0), float2( 1.0, -1.0), float2(-1.0,  1.0), float2( 1.0,  1.0)
    };
    float3 tightSum   = 0.0;
    float3 wideSum    = 0.0;
    float3 emTightMax = 0.0;
    float3 emWideMax  = 0.0;
    bool   anyEmTap   = false;
    float  threshScale = max(g_PostGradeA.z, 0.20);
    [unroll]
    for (uint i = 0u; i < 4u; ++i) {
        float2 suv   = clamp(uv + kBox[i] * srcTexel, 0.001, 0.999);
        float3 s     = max(g_SrcColor5.SampleLevel(g_LinearClamp, suv, 0).rgb, 0.0);
        bool   isEmTap = (max(s.r, max(s.g, s.b)) > 0.04) && (g_GbufSize.x > 1u && g_GbufSize.y > 1u) &&
                         ((uint(round(g_Color1.Load(int3(UvToGbufPx(suv), 0)).a * 255.0)) & MAT_EMISSIVE_TIER_MASK) > 0u);
        if (isEmTap) {
            // Preserve small distant emissives (1-2px torches/lanterns/lava) from bilinear dilution below threshold
            float3 sPt = max(g_SrcColor5.SampleLevel(g_PointClamp, suv, 0).rgb, 0.0);
            if (max(sPt.r, max(sPt.g, sPt.b)) <= 120.0) {
                s = max(s, sPt);
            }
        }
        if ((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u) {
            if (max(s.r, max(s.g, s.b)) > 120.0) {
                s = max(g_Color0.SampleLevel(g_LinearClamp, suv, 0).rgb, 0.0);
            }
            float c7b = g_Color7.SampleLevel(g_PointClamp, suv, 0).a;
            if (c7b > 0.10 && c7b < 0.85) {
                // w46: Sample clean DXR glass/water (g_Color0) instead of Mojang hazy cyan glass pane in deferredHdr
                s = max(g_Color0.SampleLevel(g_LinearClamp, suv, 0).rgb, 0.0);
            }
        }
        bool isHandBloomPx = false;
        if ((g_Flags & POST_FLAG_HAS_HAND_DEPTH) != 0u) {
            float hdB = g_HandDepth.SampleLevel(g_PointClamp, suv, 0);
            if (hdB > 1e-5 && hdB < (1.0 - 1e-5)) {
                // w53: Bounded Reinhard hand bloom cap (stops 20..100+ unshadowed morning VV lux from blooming hand/rockets)
                float hL = Luminance(s);
                float hCap = lerp(0.18, 0.55, nightBloomFogW);
                s *= (hCap * rcp(1.0 + hL * 1.65));
                isHandBloomPx = true;
            }
        }
        float beaconWB = 0.0;
        if (!isHandBloomPx && (g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u) {
            // w53/w83/A4: Bounded Reinhard forward-overlay bloom cap, preserving vivid near & distant BeaconBeam HDR across sky & LOD terrain
            float c7h = g_Color7.SampleLevel(g_PointClamp, suv, 0).a;
            if (c7h <= 0.10) {
                float3 preH       = max(g_Color0.SampleLevel(g_LinearClamp, suv, 0).rgb, 0.0);
                float3 fwdDiffH   = s - preH;
                float3 fwdAdd     = max(fwdDiffH, 0.0);
                float  fL         = Luminance(fwdAdd);
                float  sPeak      = max(s.r, max(s.g, s.b));
                float  preHPeak   = max(preH.r, max(preH.g, preH.b));
                float  addPeakB   = max(fwdAdd.r, max(fwdAdd.g, fwdAdd.b));
                float  excessPeak = max(abs(fwdDiffH.r), max(abs(fwdDiffH.g), abs(fwdDiffH.b)));
                bool   isSkyB     = IsFarSkyDepth(g_Depth0.SampleLevel(g_PointClamp, suv, 0));
                float  nearWB     = 0.0;
                float  farWB      = 0.0;
                if (excessPeak > 0.030) {
                    // Unified narrow vertical BeaconBeam geometry guard across sky AND terrain (supports single & triple side-by-side beams!):
                    // 3 horizontal taps (1x, 2x, 4x hOffU = 0.83%, 1.67%, 3.33% screen width) always find the air gap between triple beacons
                    // while rejecting wide white/yellow hanging banners (8%..25% wide) so banners NEVER bloom like neon signs!
                    float2 hOffU  = float2(max(1.0 / 120.0, 12.0 * srcTexel.x), 0.0);
                    float2 vOffU  = float2(0.0, max(1.0 / 120.0, 10.0 * srcTexel.y));
                    float3 l1B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv - hOffU,       0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv - hOffU,       0.001, 0.999), 0).rgb);
                    float3 l2B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv - hOffU * 2.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv - hOffU * 2.0, 0.001, 0.999), 0).rgb);
                    float3 l3B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv - hOffU * 4.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv - hOffU * 4.0, 0.001, 0.999), 0).rgb);
                    float3 r1B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv + hOffU,       0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv + hOffU,       0.001, 0.999), 0).rgb);
                    float3 r2B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv + hOffU * 2.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv + hOffU * 2.0, 0.001, 0.999), 0).rgb);
                    float3 r3B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv + hOffU * 4.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv + hOffU * 4.0, 0.001, 0.999), 0).rgb);
                    float3 u1B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv - vOffU,       0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv - vOffU,       0.001, 0.999), 0).rgb);
                    float3 d1B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv + vOffU,       0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv + vOffU,       0.001, 0.999), 0).rgb);
                    float3 u2B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv - vOffU * 5.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv - vOffU * 5.0, 0.001, 0.999), 0).rgb);
                    float3 d2B    = abs(g_SrcColor5.SampleLevel(g_LinearClamp, clamp(suv + vOffU * 5.0, 0.001, 0.999), 0).rgb - g_Color0.SampleLevel(g_LinearClamp, clamp(suv + vOffU * 5.0, 0.001, 0.999), 0).rgb);
                    float  lMinB  = min(max(l1B.r, max(l1B.g, l1B.b)), min(max(l2B.r, max(l2B.g, l2B.b)), max(l3B.r, max(l3B.g, l3B.b))));
                    float  rMinB  = min(max(r1B.r, max(r1B.g, r1B.b)), min(max(r2B.r, max(r2B.g, r2B.b)), max(r3B.r, max(r3B.g, r3B.b))));
                    float  vMax1B = max(max(u1B.r, max(u1B.g, u1B.b)), max(d1B.r, max(d1B.g, d1B.b)));
                    float  vMax2B = max(max(u2B.r, max(u2B.g, u2B.b)), max(d2B.r, max(d2B.g, d2B.b)));
                    float  hThrB  = isSkyB ? 0.44 : 0.34;
                    float  vThrB  = isSkyB ? 0.24 : 0.30;
                    if (max(lMinB, rMinB) < excessPeak * hThrB && vMax1B > excessPeak * vThrB && vMax2B > excessPeak * (vThrB * 0.72)) {
                        nearWB = (sPeak > preHPeak + 0.24) ? smoothstep(1.20, 2.50, sPeak) : 0.0;
                        farWB  = smoothstep(0.030, 0.16, excessPeak);
                    }
                }
                beaconWB          = max(nearWB, farWB);
                float3 bGainAdd   = (addPeakB > 0.03) ? (fwdAdd * lerp(1.85, 3.20, nightBloomFogW))
                                                      : (max(s, float3(0.08, 0.08, 0.08)) * lerp(1.45, 2.10, nightBloomFogW));
                float3 bBloomBase = (nearWB >= farWB) ? s : (preH + bGainAdd);
                float  bPeak      = max(bBloomBase.r, max(bBloomBase.g, bBloomBase.b));
                float3 bBloomCol  = bBloomBase * ((bPeak > 6.0) ? ((6.0 + (bPeak - 6.0) * 0.25) * rcp(bPeak)) : 1.0);
                float3 nBloomCol  = s;
                if (excessPeak > 0.03) {
                    float fCap = lerp(0.14, 0.26, nightBloomFogW);
                    // Prevent opaque forward white/yellow banners (even in front of bright sky!) from blooming
                    float3 bannerSafe = min(s * 0.45, float3(0.55, 0.55, 0.55));
                    float3 partSafe   = preH + fwdAdd * (fCap * rcp(1.0 + fL * 1.15));
                    nBloomCol = (fL > 0.03 && sPeak > preHPeak + 0.12) ? min(partSafe, bannerSafe + preH * 0.35) : partSafe;
                }
                s = lerp(nBloomCol, bBloomCol, beaconWB);
            }
        }
        float tapMist = distMist;
        if ((g_Flags & POST_FLAG_HAS_BEDROCK_LOD) != 0u && !isHandBloomPx && !isEmTap) {
            // Pre-LOD bloom: replace occluded behind-mountain sky glare with fogged + volumetric BedrockLOD radiance
            // so sunlit LOD water glints, snow peaks, and distant glowing towns/lava bloom continuously across the seam!
            bool  hasNatGbB = ((g_Flags & POST_FLAG_HAS_NATIVE_GBUF) != 0u);
            int2  outPxB    = UvToOutPx(suv);
            float rawNatDB  = hasNatGbB ? g_NativeDepth.Load(int3(outPxB, 0)) : g_Depth0.SampleLevel(g_PointClamp, suv, 0);
            bool  natSkyB   = IsFarSkyDepth(rawNatDB) && IsFarSkyDepth(g_Depth0.SampleLevel(g_PointClamp, suv, 0));
            float c7LodB    = g_Color7.SampleLevel(g_PointClamp, suv, 0).a;
            bool  blkLodB   = (c7LodB >= 0.05 && c7LodB <= 0.44) || (c7LodB > 0.88);
            if (natSkyB && !blkLodB) {
                float lodDistB = g_LodDepth.Load(int3(outPxB, 0));
                if (lodDistB > 10.0) {
                    float4 c0TapB        = g_Color0.SampleLevel(g_PointClamp, suv, 0);
                    bool   cloudInFrontB = (c0TapB.a < -0.5) && ((-c0TapB.a) < lodDistB - 24.0);
                    if (!cloudInFrontB) {
                        float4 lodTapB = g_LodColor.Load(int3(outPxB, 0));
                        float3 lodB    = max(lodTapB.rgb, 0.0);
                        float  fogStB  = max(g_LodFogColor.a, 16.0);
                        float  maxDB   = max(g_LodParams.z, 256.0);
                        float  farZB   = (g_DepthInverted != 0u) ? 0.001 : 0.999;
                        float3 rayDirB = normalize(ReconstructRelPos(suv, farZB));
                        uint   dimIdB  = uint(round(max(g_PostArtC.w, 0.0)));
                        float3 baseFB  = (g_LodFogColor.a > 0.5) ? max(g_LodFogColor.rgb, 0.0) : float3(0.0, 0.0, 0.0);
                        float3 fogCB   = EvalDirectionalLodFogColor(baseFB, rayDirB, dimIdB);
                        float  horTB   = smoothstep(maxDB * 0.76, maxDB, lodDistB);
                        float  fogTB   = clamp(1.0 - exp(-max(lodDistB - fogStB, 0.0) * max(g_LodParams.w, 0.0)), 0.0, 0.90);
                        lodB = lerp(lodB, fogCB, saturate(max(fogTB, horTB)));
                        float3 volB    = SampleLodVolumetric(suv, lodDistB);
                        float  volLB   = Luminance(volB);
                        lodB = lodB * rcp(1.0 + volLB * 0.40) + volB;
                        if (lodTapB.a > 1.25) {
                            isEmTap = true;
                        }
                        float3 beaconAddB = (beaconWB > 0.05) ? max(s - max(c0TapB.rgb, 0.0), 0.0) : float3(0.0, 0.0, 0.0);
                        s = lodB + beaconAddB;
                        tapMist = 0.0;
                    }
                }
            }
        }
        // v1.3 W2b: Energy-conserving firefly-clamped box prefilter + distant emissive peak retention
        // (eliminates 15-30x Karis collapse when distant glowing blocks shrink below a 4x4 bloom tile).
        float lum = Luminance(s);
        if (!isEmTap && lum > 8.0) {
            float capL = 8.0 + (lum - 8.0) * rcp(1.0 + (lum - 8.0) * 0.25);
            s  *= capL * rcp(max(lum, 1e-4));
            lum = capL;
        }
        float  invL  = rcp(max(lum, 1e-4));
        float3 tBr   = s * (max(lum - 0.95 * threshScale, 0.0) * invL);
        float  wSoft = max(lum - 0.44 * threshScale, 0.0) * invL;
        float3 wBr   = s * (wSoft * 0.82 + tapMist * (0.55 + 0.55 * smoothstep(0.02, 0.25, lum)));
        tightSum    += tBr;
        wideSum     += wBr;
        if (isEmTap && !isHandBloomPx) {
            anyEmTap   = true;
            emTightMax = max(emTightMax, min(tBr, float3(10.0, 10.0, 10.0)));
            emWideMax  = max(emWideMax,  min(wBr, float3(10.0, 10.0, 10.0)));
        }
    }
    float3 tightCol = tightSum * 0.25;
    float3 wideCol  = wideSum  * 0.25;
    if (anyEmTap) {
        float distantEmW = smoothstep(14.0, 48.0, tapDist) * 0.72;
        tightCol = max(tightCol, lerp(tightCol, emTightMax * 0.62, distantEmW));
        wideCol  = max(wideCol,  lerp(wideCol,  emWideMax  * 0.62, distantEmW));
    }
    g_OutColor5[px] = float4(tightCol * 0.41 + wideCol * 0.59, 1.0);
}

[numthreads(8, 8, 1)]
void CSBloomDownsample(uint3 tid : SV_DispatchThreadID) {
    uint2 px = tid.xy;
    if (px.x >= g_BloomEighthSize.x || px.y >= g_BloomEighthSize.y) {
        return;
    }
    float2 uv = (float2(px) + 0.5) * rcp(max(float2(g_BloomEighthSize), float2(1.0, 1.0)));
    float2 ht = rcp(max(float2(g_BloomQtrSize), float2(1.0, 1.0)));
    float3 c  = g_SrcColor5.SampleLevel(g_LinearClamp, uv, 0).rgb * 0.5;
    c        += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-1.0, -1.0) * ht, 0.001, 0.999), 0).rgb * 0.125;
    c        += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 1.0, -1.0) * ht, 0.001, 0.999), 0).rgb * 0.125;
    c        += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-1.0,  1.0) * ht, 0.001, 0.999), 0).rgb * 0.125;
    c        += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 1.0,  1.0) * ht, 0.001, 0.999), 0).rgb * 0.125;
    g_OutColor5[px] = float4(max(c, 0.0), 1.0);
}

[numthreads(8, 8, 1)]
void CSBloomUpsample(uint3 tid : SV_DispatchThreadID) {
    uint2 px = tid.xy;
    if (px.x >= g_BloomQtrSize.x || px.y >= g_BloomQtrSize.y) {
        return;
    }
    float2 uv = (float2(px) + 0.5) * rcp(max(float2(g_BloomQtrSize), float2(1.0, 1.0)));
    float2 ht = rcp(max(float2(g_BloomEighthSize), float2(1.0, 1.0)));
    float3 wideUp;
    if (g_BloomQuality >= 2u) {
        float3 s = 0.0;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-1.5,  0.0) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 1.5,  0.0) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.0, -1.5) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.0,  1.5) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-0.85, -0.85) * ht, 0.001, 0.999), 0).rgb * 2.0;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.85, -0.85) * ht, 0.001, 0.999), 0).rgb * 2.0;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-0.85,  0.85) * ht, 0.001, 0.999), 0).rgb * 2.0;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.85,  0.85) * ht, 0.001, 0.999), 0).rgb * 2.0;
        wideUp = s * (1.0 / 12.0);
    } else {
        float3 s = 0.0;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-0.85, -0.85) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.85, -0.85) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2(-0.85,  0.85) * ht, 0.001, 0.999), 0).rgb;
        s += g_SrcColor5.SampleLevel(g_LinearClamp, clamp(uv + float2( 0.85,  0.85) * ht, 0.001, 0.999), 0).rgb;
        wideUp = s * 0.25;
    }
    float3 tightQtr = g_BloomTex.SampleLevel(g_LinearClamp, uv, 0).rgb;
    g_OutColor5[px] = float4(max(lerp(tightQtr, wideUp, 0.62), 0.0), 1.0);
}

float3 AgxContrastApprox(float3 x) {
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}

float3 ToneMapKhronos(float3 color, float sc, float dSat) {
    float3 col = max(color, float3(0.0, 0.0, 0.0)) * 0.80;
    float peak = max(col.r, max(col.g, col.b));
    if (peak >= sc) {
        float d       = 1.0 - sc;
        float newPeak = 1.0 - (d * d) * rcp(peak + d - sc);
        col          *= newPeak * rcp(max(peak, 1e-5));
        float g       = 1.0 - rcp(dSat * (peak - newPeak) + 1.0);
        // v1.3 W2c: Keep fiery orange lava/fire rolling into golden-amber instead of pastel peach-white
        bool  warmEm  = (color.r > color.b * 4.0) && (color.r > color.g * 1.05);
        float3 hiRoll = warmEm ? float3(newPeak, newPeak * 0.68, newPeak * 0.10) : float3(newPeak, newPeak, newPeak);
        col           = lerp(col, hiRoll, warmEm ? (g * 0.72) : g);
    }
    return saturate(LinearToSrgb(saturate(col)));
}

float3 ToneMapAgXClassic(float3 color) {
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

float3 ToneMapSelect(float3 color) {
    uint tmMode = uint(round(g_PostGradeD.z));
    float dSat  = clamp(g_PostGradeD.y, 0.0, 0.80);
    if (tmMode == 0u) {
        return ToneMapKhronos(color, 0.68, dSat);
    } else if (tmMode == 2u) {
        return ToneMapAgXClassic(color);
    }
    // Mode 1 (Default): Soft Filmic Reimagined with warm blackbody fire/lava protection
    float lHdr = Luminance(color);
    if (lHdr > 1.15) {
        float hiW = saturate((lHdr - 1.15) * 0.45) * dSat;
        bool isWarmFire = (color.r > color.b * 3.5) && (color.g > color.b * 1.4);
        float3 hiTgt = isWarmFire ? (float3(1.22, 0.82, 0.26) * lHdr) : lHdr.xxx;
        color = lerp(color, hiTgt, hiW * (isWarmFire ? 0.42 : 0.65));
    }
    float3 s = ToneMapKhronos(color, 0.62, dSat);
    float up = clamp(g_PostGradeC.z, 0.60, 1.50);
    if (abs(up - 1.0) > 1e-3) {
        float hiMask = smoothstep(0.50, 1.0, Luminance(s));
        s = lerp(s, pow(max(s, 1e-5), up), hiMask);
    }
    return saturate(s);
}

float InterleavedGradientNoise(float2 px) {
    return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

// Crisp 3x5 bitmap badge in top-right corner ("VRT 5.2 U/P/B/Q/D [F8]")
float3 ApplyVersionBadge(float3 col, float2 fragCoord) {
    int modeGlyph = 27502; // D
    if (g_DlssMode == 0u)      modeGlyph = 23407; // U
    else if (g_DlssMode == 1u) modeGlyph = 31716; // P
    else if (g_DlssMode == 2u) modeGlyph = 27566; // B
    else if (g_DlssMode == 3u) modeGlyph = 31609; // Q

    int glyphs[13] = {
        23402, // V
        27565, // R
        29842, // T
        0,     // space
        31183, // 5
        2,     // .
        29671, // 2
        0,     // space
        modeGlyph,
        0,     // space
        31188, // F
        31727, // 8
        0
    };

    const float scale = (g_OutSize.y >= 1800u) ? 3.0 : 2.0;
    const float padX  = 14.0;
    const float padY  = 14.0;
    const float textW = 47.0 * scale;
    const float textH = 5.0 * scale;

    float2 topRight = float2(float(g_OutSize.x) - padX - textW, float(g_OutSize.y) - padY - textH);
    float2 local    = fragCoord - topRight;

    if (local.x >= -6.0 && local.x <= textW + 6.0 && local.y >= -5.0 && local.y <= textH + 5.0) {
        col = lerp(col, float3(0.03, 0.04, 0.06), 0.62);
    }
    if (local.x >= 0.0 && local.x < textW && local.y >= 0.0 && local.y < textH) {
        bool yDown = (g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u;
        int gx   = int(floor(local.x / scale));
        int gy   = yDown ? int(floor(local.y / scale)) : (4 - int(floor(local.y / scale)));
        int ch   = gx / 4;
        int colX = gx - ch * 4;
        if (ch >= 0 && ch < 12 && colX < 3) {
            int bit = (4 - gy) * 3 + (2 - colX);
            if (((glyphs[ch] >> bit) & 1) != 0) {
                col = float3(0.95, 0.98, 1.0);
            }
        }
    }
    return col;
}

[numthreads(8, 8, 1)]
void CSFinalPost(uint3 tid : SV_DispatchThreadID) {
    uint2 px = tid.xy;
    if (px.x >= g_OutSize.x || px.y >= g_OutSize.y) {
        return;
    }

    float2 fragCoord = float2(px) + 0.5;
    float2 uv        = fragCoord / float2(g_OutSize);
    float2 texel     = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));

    if (g_DebugView == 3u) {
        float2 mv  = g_Color4.SampleLevel(g_LinearClamp, uv, 0);
        float3 dbg = float3(saturate(abs(mv) * 50.0), 0.0);
        if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) dbg = ApplyVersionBadge(dbg, fragCoord);
        g_OutColor5[px] = float4(dbg, 1.0);
        return;
    }
    if (g_DebugView == 4u) {
        float3 nrm = saturate(g_Color3.SampleLevel(g_LinearClamp, uv, 0).rgb * 0.5 + 0.5);
        if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) nrm = ApplyVersionBadge(nrm, fragCoord);
        g_OutColor5[px] = float4(nrm, 1.0);
        return;
    }
    if (g_DebugView == 5u) {
        float3 alb = LinearToSrgb(saturate(g_Color1.SampleLevel(g_LinearClamp, uv, 0).rgb));
        if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) alb = ApplyVersionBadge(alb, fragCoord);
        g_OutColor5[px] = float4(alb, 1.0);
        return;
    }
    if (g_DebugView == 6u) {
        float4 c2  = g_Color2.SampleLevel(g_LinearClamp, uv, 0);
        float3 dbg = (uv.y < 0.05) ? float3(c2.a, c2.a, c2.a) : LinearToSrgb(saturate(c2.rgb));
        if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) dbg = ApplyVersionBadge(dbg, fragCoord);
        g_OutColor5[px] = float4(dbg, 1.0);
        return;
    }
    if (g_DebugView == 7u) {
        float3 sa = LinearToSrgb(saturate(g_DlssSpecAlbedo.SampleLevel(g_LinearClamp, uv, 0).rgb));
        if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) sa = ApplyVersionBadge(sa, fragCoord);
        g_OutColor5[px] = float4(sa, 1.0);
        return;
    }

    float2 sampleUv = uv;
    if ((g_Flags & POST_FLAG_UNDERWATER_FX) != 0u && g_EyeMedium == 1u) {
        float distAmt = g_UnderwaterDistort * 0.00055;
        sampleUv.x   += sin(uv.y * 18.0 + g_CamUp.w * 2.4) * distAmt;
        sampleUv.y   += cos(uv.x * 15.0 - g_CamUp.w * 2.0) * distAmt;
        sampleUv      = clamp(sampleUv, 0.002, 0.998);
    } else if (g_PostOpticsB.x > 0.01 && g_DebugView == 0u && (g_Flags & POST_FLAG_BLOOM) != 0u && g_BloomQuality > 0u) {
        // Rising heat shimmer above hot orange/lava bloom & emissive sources (1.2 W3: quantized pixel-column shimmer in DitherTracer)
        float3 hotB   = max(g_BloomTex.SampleLevel(g_LinearClamp, uv, 0).rgb, 0.0);
        float  heatW  = smoothstep(0.35, 1.80, hotB.r - hotB.b * 0.85) * g_PostOpticsB.x;
        if (g_PostArtC.y > 0.005 && g_GbufSize.x > 1u && g_GbufSize.y > 1u) {
            bool  yDownH = (g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u;
            float dirDn  = yDownH ? 1.0 : -1.0;
            float lavaW  = 0.0;
            [unroll] for (uint hi = 1u; hi <= 2u; ++hi) {
                float2 pUv = clamp(uv + float2(0.0, dirDn * float(hi) * 0.022), 0.002, 0.998);
                float4 pc1 = g_Color1.Load(int3(UvToGbufPx(pUv), 0));
                uint   pem = uint(round(pc1.a * 255.0)) & MAT_EMISSIVE_TIER_MASK;
                if (pem >= 10u && pc1.r > pc1.b * 1.75 && pc1.r > 0.36) {
                    lavaW = max(lavaW, 1.10 - float(hi) * 0.32);
                }
            }
            heatW = max(heatW, lavaW * g_PostOpticsB.x * saturate(g_PostArtC.y));
        }
        if (heatW > 0.01) {
            float  tH    = g_CamUp.w * (3.6 * max(g_PostOpticsB.y, 0.1));
            float  hAmt  = heatW * 0.00045;
            float2 smOff = float2(sin(uv.y * 42.0 - tH) * hAmt, cos(uv.x * 34.0 - tH * 0.8) * (hAmt * 0.5));
            if (g_PostArtC.y > 0.005) {
                float  colId = floor(uv.x * 480.0);
                float  rowId = floor(uv.y * 180.0);
                float  tStep = floor(tH * 2.2);
                float  qWave = floor(sin(colId * 1.65 + rowId * 0.45 - tStep * 1.15) * 1.5 + 0.5);
                float2 pxOff = float2(qWave * texel.x * (2.2 * heatW * g_PostArtC.y), 0.0);
                smOff        = lerp(smOff, pxOff, saturate(g_PostArtC.y));
            }
            sampleUv = clamp(sampleUv + smOff, 0.002, 0.998);
        }
    }

    float3 hdr;
    bool isSelOutlinePx  = false;
    bool isLodPx         = false;
    bool isLodEmissivePx = false;
    bool isLodBlocklitPx = false;
    if (g_DebugView == 1u) {
        hdr = max(g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0);
    } else {
        float handD   = ((g_Flags & POST_FLAG_HAS_HAND_DEPTH) != 0u) ? g_HandDepth.Load(int3(px, 0)) : 1.0;
        bool isHandPx = ((g_Flags & POST_FLAG_HAS_HAND_DEPTH) != 0u) && (handD > 1e-5 && handD < (1.0 - 1e-5));
        if ((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u && !isHandPx) {
            int2   selMax   = int2(g_OutSize) - 1;
            int2   selI     = int2(px);
            float3 exactSel = max(g_SelOutlineSnap.Load(int3(selI, 0)).rgb, 0.0);
            bool   selC     = (exactSel.r > 120.0 && exactSel.g > 120.0 && exactSel.b > 120.0);
            if (!selC) {
                float3 sR = g_SelOutlineSnap.Load(int3(clamp(selI + int2(1, 0), 0, selMax), 0)).rgb;
                float3 sD = g_SelOutlineSnap.Load(int3(clamp(selI + int2(0, 1), 0, selMax), 0)).rgb;
                selC = (sR.r > 120.0 && sR.g > 120.0 && sR.b > 120.0) || (sD.r > 120.0 && sD.g > 120.0 && sD.b > 120.0);
            }
            isSelOutlinePx = selC;
        }
        hdr = isSelOutlinePx
            ? max(g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0)
            : max(g_SrcColor5.SampleLevel(g_LinearClamp, isHandPx ? uv : sampleUv, 0).rgb, 0.0);
        if (!isSelOutlinePx && !isHandPx && (g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u && max(hdr.r, max(hdr.g, hdr.b)) > 120.0) {
            hdr = max(g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0);
        }
        bool isFwdBannerOverWater = false;
        bool isDilatedActorGbuf   = false;
        if ((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u && !isHandPx && g_GbufSize.x > 1u && g_GbufSize.y > 1u) {
            int2 gMaxA = int2(g_GbufSize) - 1;
            int2 gCenA = UvToGbufPx(sampleUv);
            float a0 = g_Color3.Load(int3(gCenA, 0)).a;
            float a1 = g_Color3.Load(int3(clamp(gCenA + int2( 1, 0), 0, gMaxA), 0)).a;
            float a2 = g_Color3.Load(int3(clamp(gCenA + int2(-1, 0), 0, gMaxA), 0)).a;
            float a3 = g_Color3.Load(int3(clamp(gCenA + int2( 0, 1), 0, gMaxA), 0)).a;
            float a4 = g_Color3.Load(int3(clamp(gCenA + int2( 0,-1), 0, gMaxA), 0)).a;
            float aMax = max(a0, max(max(a1, a2), max(a3, a4)));
            isDilatedActorGbuf = (aMax > 0.60 && aMax < 0.88);
        }
        if ((g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u && !isHandPx) {
            float c7a = g_Color7.SampleLevel(g_PointClamp, sampleUv, 0).a;
            if (c7a > 0.10 && c7a < 0.85) {
                float3 vrtHdr = max(g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0);
                float3 wDiff    = hdr - vrtHdr;
                float  wMinDrop = min(wDiff.r, min(wDiff.g, wDiff.b));
                float  wAbsDiff = abs(wDiff.r) + abs(wDiff.g) + abs(wDiff.b);
                float  hChr     = max(hdr.r, max(hdr.g, hdr.b)) - min(hdr.r, min(hdr.g, hdr.b));
                if (c7a < 0.37) {
                    // Preserve opaque hardware-tagged banners/entities in front of DXR water while compressing additive rain streaks
                    if (isDilatedActorGbuf || wMinDrop < -0.012 || (wAbsDiff > 0.035 && hChr > 0.045)) {
                        isFwdBannerOverWater = true;
                    } else {
                        float3 rainAdd = max(wDiff, 0.0);
                        float  rLum    = Luminance(rainAdd);
                        hdr = vrtHdr + rainAdd * ((rLum > 0.01) ? (0.24 * rcp(1.0 + rLum * 1.45)) : 0.0);
                    }
                } else if (isDilatedActorGbuf && wAbsDiff > 0.012) {
                    // Preserve hardware-tagged banners/entities standing in front of glass
                    isFwdBannerOverWater = true;
                } else {
                    hdr = vrtHdr;
                }
            }
        }
        // w80: Deterministic sun-elevation day/night factor (zero view/probe lag or flicker)
        float sunEl   = g_PostGradeD.w;
        float dayFwdW = smoothstep(-0.08, 0.25, sunEl);
        bool isFwdOverlayHand = isHandPx;
        bool isRailRelit      = false;
        bool isOpaqueFwdDrawn = false;
        float  fwdGlowKeepW   = 0.0;
        float  beaconW        = 0.0;
        float3 savedBeaconAdd = float3(0.0, 0.0, 0.0);
        float3 savedBeaconCol = float3(0.0, 0.0, 0.0);
        if (!isFwdOverlayHand && !isSelOutlinePx && (g_Flags & POST_FLAG_HAS_FORWARD_HDR) != 0u) {
            float c7Chk = g_Color7.SampleLevel(g_PointClamp, sampleUv, 0).a;
            if (c7Chk <= 0.10 || isFwdBannerOverWater) {
                float3 preF    = max(g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0);
                float3 fwdDiff = abs(hdr - preF);
                float  diffSum = fwdDiff.r + fwdDiff.g + fwdDiff.b;
                int2   fwdGp   = (g_GbufSize.x > 1u && g_GbufSize.y > 1u) ? UvToGbufPx(sampleUv) : int2(0, 0);
                float4 c3Mask  = g_Color3.Load(int3(fwdGp, 0));
                uint   pfMask  = uint(round(g_Color1.Load(int3(fwdGp, 0)).a * 255.0));
                bool   isRailU = ((pfMask & MAT_FLAG_WATER_TRANSMISSIVE) == 0u) && (c3Mask.a > 0.15 && c3Mask.a < 0.40);
                if (isRailU && diffSum > 0.008) {
                    // w57/w80: Unified day/night/indoor/outdoor forward rail relighting scaled for 0.20x pre-exposure
                    float3 hdrOrig = hdr;
                    float2 outInv  = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));
                    float3 pkRgb   = hdrOrig;
                    static const float2 kPeakOff[8] = {
                        float2(-10.0, 0.0), float2(10.0, 0.0), float2(0.0, -10.0), float2(0.0, 10.0),
                        float2(-22.0, -14.0), float2(22.0, -14.0), float2(-22.0, 14.0), float2(22.0, 14.0)
                    };
                    [unroll] for (uint pi = 0u; pi < 8u; ++pi) {
                        float2 puv  = clamp(sampleUv + kPeakOff[pi] * outInv, 0.002, 0.998);
                        float  pC3a = g_Color3.SampleLevel(g_PointClamp, puv, 0).a;
                        if (pC3a > 0.15 && pC3a < 0.40) {
                            float3 pHdr = max(g_SrcColor5.SampleLevel(g_PointClamp, puv, 0).rgb, 0.0);
                            float3 pPre = max(g_Color0.SampleLevel(g_LinearClamp, puv, 0).rgb, 0.0);
                            float3 pDif = abs(pHdr - pPre);
                            if ((pDif.r + pDif.g + pDif.b) > 0.008) {
                                pkRgb = max(pkRgb, pHdr);
                            }
                        }
                    }
                    float3 irrAcc = float3(0.0, 0.0, 0.0);
                    static const float2 kIrrOff[5] = {
                        float2(0.0, 0.0), float2(-9.0, 0.0), float2(9.0, 0.0), float2(0.0, -9.0), float2(0.0, 9.0)
                    };
                    [unroll] for (uint ri = 0u; ri < 5u; ++ri) {
                        float2 ruv = clamp(sampleUv + kIrrOff[ri] * outInv, 0.002, 0.998);
                        float3 rc0 = max(g_Color0.SampleLevel(g_LinearClamp, ruv, 0).rgb, 0.0);
                        float3 rc1 = clamp(g_Color1.SampleLevel(g_LinearClamp, ruv, 0).rgb, 0.07, 0.99);
                        irrAcc    += min(rc0 * rcp(rc1), float3(3.0, 3.0, 3.0));
                    }
                    float3 irrLoc   = irrAcc * 0.20;
                    float  pkLum    = max(Luminance(pkRgb), 0.04);
                    float3 pkNorm   = max(pkRgb, float3(pkLum, pkLum, pkLum) * 0.35);
                    float3 refLight = lerp(float3(pkLum, pkLum, pkLum), pkNorm, 0.62);
                    float3 railAlb  = clamp((hdrOrig * rcp(max(refLight, float3(0.03, 0.03, 0.03)))) * 0.50, 0.02, 0.76);
                    hdr = railAlb * irrLoc;
                    if (hdrOrig.r > hdrOrig.g * 2.4 && hdrOrig.r > hdrOrig.b * 2.4 && Luminance(hdrOrig) > 0.04) {
                        hdr += float3(0.55, 0.04, 0.025);
                    }
                    isRailRelit = true;
                } else if (!isRailU) {
                    float3 fwdSigned = hdr - preF;
                    // w83: R11G11B10_FLOAT Blue has 5 mantissa bits (1/32 = 0.03125/bin); prevent bright blue sky from false-triggering forward overlay
                    float3 qEps      = max(preF, 0.0) * float3(0.016, 0.016, 0.035) + 0.004;
                    float3 fwdExcess = max(abs(fwdSigned) - qEps, 0.0);
                    float  excessMag = fwdExcess.r + fwdExcess.g + fwdExcess.b;
                    float3 fwdAdd    = max(fwdSigned, 0.0);
                    float  fLum      = Luminance(fwdAdd);
                    bool   isSkyDepth = (g_GbufSize.x > 1u && g_GbufSize.y > 1u)
                        ? IsFarSkyDepth(g_Depth0.Load(int3(fwdGp, 0)))
                        : false;
                    if ((g_Flags & POST_FLAG_HAS_HAND_DEPTH) == 0u && sampleUv.y > 0.32 && (diffSum * rcp(preF.r + preF.g + preF.b + 0.04)) > 0.28) {
                        // Note: Only fallback-classify bottom-right hand if handDepth unavailable AND not F1 soft particle
                        bool isPortalSkip = (fwdAdd.r > fwdAdd.g * 1.35 && fwdAdd.b > fwdAdd.g * 1.35);
                        if (!isPortalSkip && sampleUv.x > 0.45 && fLum > 0.08) { isFwdOverlayHand = true; }
                    }
                    if (!isFwdOverlayHand && excessMag <= 0.002 && isSkyDepth) {
                        // w83: Sky pixels with no forward beam/particle read full 16-bit float preF (never 5-bit Blue R11G11B10_FLOAT)
                        hdr = preF;
                    }
                    if (!isFwdOverlayHand && excessMag > 0.002) {
                        bool  isPortalFwd = (fwdAdd.r > fwdAdd.g * 1.35 && fwdAdd.b > fwdAdd.g * 1.35 && fLum > 0.005);
                        bool  isActorFwd  = isDilatedActorGbuf || isFwdBannerOverWater;
                        float preLum      = Luminance(preF);
                        float hdrLum      = Luminance(hdr);
                        float prePeak     = max(preF.r, max(preF.g, preF.b));
                        float hdrPeak     = max(hdr.r, max(hdr.g, hdr.b));
                        float addPeak     = max(fwdAdd.r, max(fwdAdd.g, fwdAdd.b));
                        float excessPeak  = max(fwdExcess.r, max(fwdExcess.g, fwdExcess.b));
                        float minChanDrop = min(fwdSigned.r, min(fwdSigned.g, fwdSigned.b));
                        float hdrChroma   = max(hdr.r, max(hdr.g, hdr.b)) - min(hdr.r, min(hdr.g, hdr.b));
                        float nearBeaconW = 0.0;
                        // Unified near, distant, daytime & stained-glass BeaconBeam HDR core over sky/clouds/terrain:
                        // 3 horizontal taps (1x, 2x, 4x hOffB = 0.83%, 1.67%, 3.33% screen width) ALWAYS locate the air gap
                        // even on nearby triple side-by-side beacons, while tall vertical continuation (1x, 5x, 9x vOffB)
                        // strictly rejects hanging banners (8%..25% wide, <=2 blocks tall) so banners NEVER glow like beacons!
                        float farBeaconW = 0.0;
                        if (!isPortalFwd && excessPeak > 0.020) {
                            int2 szMaxB = int2(g_OutSize) - 1;
                            int  hOffB  = max(int(g_OutSize.x / 120u), 12);
                            int  vOffB  = max(int(g_OutSize.y / 120u), 10);
                            float2 invSB = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));
                            int2 l1PxB = clamp(int2(px) + int2(-hOffB,     0), int2(0, 0), szMaxB);
                            int2 l2PxB = clamp(int2(px) + int2(-hOffB * 2, 0), int2(0, 0), szMaxB);
                            int2 l3PxB = clamp(int2(px) + int2(-hOffB * 4, 0), int2(0, 0), szMaxB);
                            int2 r1PxB = clamp(int2(px) + int2( hOffB,     0), int2(0, 0), szMaxB);
                            int2 r2PxB = clamp(int2(px) + int2( hOffB * 2, 0), int2(0, 0), szMaxB);
                            int2 r3PxB = clamp(int2(px) + int2( hOffB * 4, 0), int2(0, 0), szMaxB);
                            int2 u1PxB = clamp(int2(px) + int2(0, -vOffB),     int2(0, 0), szMaxB);
                            int2 d1PxB = clamp(int2(px) + int2(0,  vOffB),     int2(0, 0), szMaxB);
                            int2 u2PxB = clamp(int2(px) + int2(0, -vOffB * 5), int2(0, 0), szMaxB);
                            int2 d2PxB = clamp(int2(px) + int2(0,  vOffB * 5), int2(0, 0), szMaxB);
                            int2 u3PxB = clamp(int2(px) + int2(0, -vOffB * 9), int2(0, 0), szMaxB);
                            int2 d3PxB = clamp(int2(px) + int2(0,  vOffB * 9), int2(0, 0), szMaxB);
                            float3 l1AddB = abs(g_SrcColor5.Load(int3(l1PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(l1PxB) + 0.5) * invSB, 0).rgb);
                            float3 l2AddB = abs(g_SrcColor5.Load(int3(l2PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(l2PxB) + 0.5) * invSB, 0).rgb);
                            float3 l3AddB = abs(g_SrcColor5.Load(int3(l3PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(l3PxB) + 0.5) * invSB, 0).rgb);
                            float3 r1AddB = abs(g_SrcColor5.Load(int3(r1PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(r1PxB) + 0.5) * invSB, 0).rgb);
                            float3 r2AddB = abs(g_SrcColor5.Load(int3(r2PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(r2PxB) + 0.5) * invSB, 0).rgb);
                            float3 r3AddB = abs(g_SrcColor5.Load(int3(r3PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(r3PxB) + 0.5) * invSB, 0).rgb);
                            float3 u1AddB = abs(g_SrcColor5.Load(int3(u1PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(u1PxB) + 0.5) * invSB, 0).rgb);
                            float3 d1AddB = abs(g_SrcColor5.Load(int3(d1PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(d1PxB) + 0.5) * invSB, 0).rgb);
                            float3 u2AddB = abs(g_SrcColor5.Load(int3(u2PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(u2PxB) + 0.5) * invSB, 0).rgb);
                            float3 d2AddB = abs(g_SrcColor5.Load(int3(d2PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(d2PxB) + 0.5) * invSB, 0).rgb);
                            float3 u3AddB = abs(g_SrcColor5.Load(int3(u3PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(u3PxB) + 0.5) * invSB, 0).rgb);
                            float3 d3AddB = abs(g_SrcColor5.Load(int3(d3PxB, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(d3PxB) + 0.5) * invSB, 0).rgb);
                            float  lPkB   = min(max(l1AddB.r, max(l1AddB.g, l1AddB.b)), min(max(l2AddB.r, max(l2AddB.g, l2AddB.b)), max(l3AddB.r, max(l3AddB.g, l3AddB.b))));
                            float  rPkB   = min(max(r1AddB.r, max(r1AddB.g, r1AddB.b)), min(max(r2AddB.r, max(r2AddB.g, r2AddB.b)), max(r3AddB.r, max(r3AddB.g, r3AddB.b))));
                            float  u1PkB  = max(u1AddB.r, max(u1AddB.g, u1AddB.b));
                            float  d1PkB  = max(d1AddB.r, max(d1AddB.g, d1AddB.b));
                            float  u2PkB  = max(u2AddB.r, max(u2AddB.g, u2AddB.b));
                            float  d2PkB  = max(d2AddB.r, max(d2AddB.g, d2AddB.b));
                            float  u3PkB  = max(u3AddB.r, max(u3AddB.g, u3AddB.b));
                            float  d3PkB  = max(d3AddB.r, max(d3AddB.g, d3AddB.b));
                            float  cAbs   = max(abs(fwdSigned.r), max(abs(fwdSigned.g), abs(fwdSigned.b)));
                            float  hThr   = isSkyDepth ? 0.44 : 0.34;
                            float  vThr   = isSkyDepth ? 0.22 : 0.28;
                            bool   narrowBothSides = (max(lPkB, rPkB) < cAbs * hThr);
                            bool   tallVertical    = (max(u1PkB, d1PkB) > cAbs * vThr) &&
                                                     (max(u2PkB, d2PkB) > cAbs * (vThr * 0.72)) &&
                                                     (max(u3PkB, d3PkB) > cAbs * (vThr * 0.55) || (min(u1PkB, d1PkB) > cAbs * vThr && min(u2PkB, d2PkB) > cAbs * (vThr * 0.70)));
                            if (narrowBothSides && tallVertical) {
                                nearBeaconW = (excessPeak > 0.24 && hdrPeak > prePeak + 0.24)
                                    ? smoothstep(1.20, 2.50, hdrPeak)
                                    : 0.0;
                                farBeaconW = smoothstep(0.018, 0.085, cAbs);
                            }
                        }
                        beaconW = max(nearBeaconW, farBeaconW);
                        if (isPortalFwd) {
                            // w89: Multi-layer parallax dimensional Nether portal vortex (16x16 quantized in DitherTracer, smooth in VibrantPT)
                            float  pDep   = (g_GbufSize.x > 1u && g_GbufSize.y > 1u) ? g_Depth0.Load(int3(fwdGp, 0)) : 0.5;
                            float3 pRel   = ReconstructRelPos(sampleUv, pDep);
                            float3 pDir   = (dot(pRel, pRel) > 1e-6) ? normalize(pRel) : float3(0.0, 0.0, 1.0);
                            float3 pW     = g_CamPos.xyz + pRel;
                            float  pTime  = g_CamUp.w * 1.15;
                            bool   pSnap  = ((g_Flags & POST_FLAG_TEXEL_SNAP) != 0u);
                            float3 vortex = float3(0.0, 0.0, 0.0);
                            [unroll] for (uint li = 0u; li < 4u; ++li) {
                                float  depthL = 0.25 + float(li) * 0.38;
                                float3 qP     = pW + pDir * depthL;
                                if (pSnap) qP = floor(qP * 16.0) * (1.0 / 16.0);
                                float  ang    = pTime * (0.75 + 0.35 * float(li)) + float(li) * 1.7;
                                float  s1     = sin(qP.x * 4.2 + qP.z * 4.2 + ang) * cos(qP.y * 4.5 - ang * 0.8);
                                float  s2     = sin((qP.x - qP.z) * 7.5 - qP.y * 5.2 + ang * 1.3);
                                float  eddy   = smoothstep(0.05, 0.92, 0.5 + 0.32 * s1 + 0.28 * s2);
                                float  layerW = rcp(1.0 + float(li) * 0.55);
                                float3 lCol   = lerp(float3(0.28, 0.02, 0.62), float3(1.15, 0.28, 1.65), eddy);
                                vortex       += lCol * (eddy * layerW * 0.52);
                            }
                            float3 basePortal = fwdAdd * (2.60 * rcp(1.0 + fLum * 0.85));
                            hdr = preF * 0.32 + basePortal + vortex * saturate(0.45 + fLum * 1.8);
                        } else if (isSkyDepth && !isActorFwd && beaconW <= 0.001 && addPeak <= 0.003 && hdrLum <= preLum + 0.005) {
                            // v1.3 W3b: Never let Mojang dark forward End/Overworld skyboxes overwrite VibrantPT sky (aurora/nebula/stars)
                            // while preserving soft warm firefly halos floating in front of bright sunrise skies!
                            hdr = preF;
                        } else {
                            // Strictly separate 100% opaque forward geometry (G-buffer actors + ActorBannerForwardPBR cloth/signs)
                            // from soft semi-transparent particles (fireflies, sparks, embers, smoke)!
                            // Evaluate opaqueFwdW FIRST so bright lanterns behind an opaque white banner NEVER punch stray dots through cloth!
                            float3 fwdSub       = max(-fwdSigned, 0.0);
                            float  subPeak      = max(fwdSub.r, max(fwdSub.g, fwdSub.b));
                            float  diffPeak     = max(addPeak, subPeak);
                            float  fwdDayCal    = lerp(1.25, 0.80, dayFwdW);
                            float  partAlphaEst = saturate(diffPeak * rcp(max(prePeak, 0.12) + 0.08));

                            float opaqueFwdW = isActorFwd ? 1.0 : 0.0;
                            if (opaqueFwdW < 0.999) {
                                // Corner-safe multi-pixel spatial support at +/-sRad/2 and +/-sRad:
                                // separates solid banner cloth (all the way to the bottom border over bright sunrise sky!)
                                // from small radially-decaying firefly orbs (which stay 100% in smokeCol with zero bubble edge!).
                                int2   szMaxS = int2(g_OutSize) - 1;
                                int    sRad   = max(int(g_OutSize.y / 140u), 8);
                                int    sHalf  = max(sRad / 2, 4);
                                float2 invSS  = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));
                                float3 dL1 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2(-sRad,  0), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2(-sRad,  0), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dR1 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( sRad,  0), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( sRad,  0), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dU1 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( 0, -sRad), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( 0, -sRad), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dD1 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( 0,  sRad), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( 0,  sRad), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dL0 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2(-sHalf, 0), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2(-sHalf, 0), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dR0 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( sHalf, 0), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( sHalf, 0), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dU0 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( 0,-sHalf), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( 0,-sHalf), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float3 dD0 = abs(g_SrcColor5.Load(int3(clamp(int2(px) + int2( 0, sHalf), 0, szMaxS), 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(clamp(int2(px) + int2( 0, sHalf), 0, szMaxS)) + 0.5) * invSS, 0).rgb);
                                float  hSup = max(max(max(dL1.r, max(dL1.g, dL1.b)), max(dR1.r, max(dR1.g, dR1.b))),
                                                  max(max(dL0.r, max(dL0.g, dL0.b)), max(dR0.r, max(dR0.g, dR0.b))));
                                float  vSup = max(max(max(dU1.r, max(dU1.g, dU1.b)), max(dD1.r, max(dD1.g, dD1.b))),
                                                  max(max(dU0.r, max(dU0.g, dU0.b)), max(dD0.r, max(dD0.g, dD0.b))));
                                float  supW = smoothstep(0.014, 0.036, min(hSup, vSup));

                                // 1. Background darkening / replacement (fireflies are purely additive with subPeak <= 0.004):
                                //    with spatial support, even subtle yellow-over-golden-horizon darkening stays 100% opaque!
                                float subOpaqueW = smoothstep(0.008, 0.026, subPeak) * max(supW, smoothstep(0.18, 0.45, partAlphaEst));
                                // 2. Dual-sign color replacement (adds in one RGB channel while subtracting in another -> opaque colored cloth)
                                float dualSignW  = smoothstep(0.010, 0.030, addPeak) * smoothstep(0.005, 0.016, subPeak);
                                // 3. Solid multi-pixel opaque cloth over dark roof OR bright sunrise sky (ActorBannerForwardPBR)
                                float solidClothW = supW * smoothstep(0.022, 0.058, diffPeak) *
                                                    max(smoothstep(0.010, 0.025, subPeak), smoothstep(0.28, 0.56, partAlphaEst));
                                opaqueFwdW = saturate(max(max(subOpaqueW, dualSignW), solidClothW));
                            }
                            if (opaqueFwdW > 0.50) { isOpaqueFwdDrawn = true; }

                            // Preserve glowing VibrantPT cores strictly under faint (<22% opacity) non-opaque veils (NEVER punch lanterns through opaque banners!)
                            if (!isSkyDepth && !isActorFwd && beaconW <= 0.001 && opaqueFwdW < 0.25 &&
                                hdrLum > preLum * 0.78 && hdrPeak > prePeak * 0.72 &&
                                ((max(preLum, prePeak * 0.72) > 2.0 && hdrLum < preLum) || (prePeak > 2.8 && hdrPeak < prePeak * 0.88))) {
                                hdr = preF;
                            } else {
                            // Exposure-match unshadowed Mojang forward cloth/banners (!isActorFwd) to VibrantPT diffuse shading:
                            // eliminates self-lit #FFFFFF / neon-yellow blowout under shaded roofs with ZERO sky-horizon seam!
                            float  effGain    = isActorFwd ? fwdDayCal : lerp(0.42, 0.56, dayFwdW);
                            float  opaqueCeil = isActorFwd ? lerp(0.80, 2.20, dayFwdW) : lerp(0.32, 0.72, dayFwdW);
                            float3 opaqueCol  = hdr * effGain;
                            float  fOutLum    = Luminance(opaqueCol);
                            if (fOutLum > opaqueCeil) {
                                opaqueCol *= (opaqueCeil + (fOutLum - opaqueCeil) * 0.18) * rcp(max(fOutLum, 1e-4));
                            }

                            // C0-continuous translucent/additive particle synthesis (fireflies, sparks, embers, smoke, dust):
                            // Smoothly meets raw boundary value at excessMag==0.002 with ZERO bubble edge or concentric ring banding!
                            float3 smokeCol = opaqueCol;
                            if (opaqueFwdW < 0.999) {
                                float  addChroma = max(fwdAdd.r, max(fwdAdd.g, fwdAdd.b)) - min(fwdAdd.r, min(fwdAdd.g, fwdAdd.b));
                                float  glowDom   = saturate(addPeak * rcp(addPeak + subPeak + 1e-4));
                                float  isGlowW   = smoothstep(0.32, 0.72, glowDom) * smoothstep(0.05, 0.25, addChroma * rcp(max(addPeak, 1e-4)));
                                fwdGlowKeepW     = max(fwdGlowKeepW, isGlowW * smoothstep(0.003, 0.020, addPeak));

                                // Preserve background cleanly under warm firefly halos (zero darkened blue-drained disc over sunrise sky/wood!)
                                float  subKeep   = isSkyDepth ? 0.0 : (1.0 - isGlowW * 0.92);
                                float3 basePart  = max(preF - fwdSub * subKeep, 0.0);
                                float  glowGain  = lerp(lerp(1.40, 0.85, dayFwdW), lerp(1.30, 0.92, dayFwdW), isGlowW);
                                float3 scaledAdd = fwdAdd * glowGain;
                                float  addLum    = Luminance(scaledAdd);
                                float  compRate  = lerp(lerp(0.80, 1.35, dayFwdW), lerp(0.32, 0.60, dayFwdW), isGlowW);
                                float3 fwdScaled = scaledAdd * rcp(1.0 + addLum * compRate);

                                float  edgeBlend = smoothstep(0.002, 0.007, excessMag);
                                float3 edgeRef   = isSkyDepth ? preF : hdr;
                                smokeCol         = lerp(edgeRef, basePart + fwdScaled, edgeBlend);

                                float  roomCeil  = (isSkyDepth || isGlowW > 0.45)
                                    ? 3.20
                                    : lerp(max(preLum * 2.6 + 0.16, 0.30), 2.50, smoothstep(0.35, 0.95, preLum));
                                float  smkOutLum = Luminance(smokeCol);
                                if (smkOutLum > roomCeil) {
                                    smokeCol *= (roomCeil + (smkOutLum - roomCeil) * 0.20) * rcp(max(smkOutLum, 1e-4));
                                }
                            }
                            float3 normalFwdCol  = lerp(smokeCol, opaqueCol, opaqueFwdW);
                            float3 nearBeaconCol = hdr * ((hdrPeak > 5.5) ? ((5.5 + (hdrPeak - 5.5) * 0.25) * rcp(hdrPeak)) : 1.0);
                            // Preserve true stained-glass hue (emerald green, bright cyan, ruby, violet, white) on near & distant beacons!
                            float3 farBoostAdd   = fwdAdd * lerp(6.50, 2.25, dayFwdW);
                            float  farAddL       = Luminance(farBoostAdd);
                            if (farBeaconW > 0.05 && farAddL < 1.15) {
                                float3 rawTint  = (hdrPeak > 0.06) ? max(hdr, float3(0.04, 0.04, 0.04)) : float3(0.45, 0.72, 0.92);
                                float  rawPeak  = max(rawTint.r, max(rawTint.g, rawTint.b));
                                float3 beamTint = (farAddL > 0.06) ? (farBoostAdd * rcp(max(max(farBoostAdd.r, max(farBoostAdd.g, farBoostAdd.b)), 1e-4)))
                                                                   : (rawTint * rcp(max(rawPeak, 1e-4)));
                                farBoostAdd     = beamTint * lerp(1.65, 1.35, dayFwdW);
                            }
                            float3 farRawCol     = preF + farBoostAdd;
                            float  farPeak       = max(farRawCol.r, max(farRawCol.g, farRawCol.b));
                            float3 farBeaconCol  = farRawCol * ((farPeak > 5.5) ? ((5.5 + (farPeak - 5.5) * 0.25) * rcp(farPeak)) : 1.0);
                            float3 beaconCore    = lerp(farBeaconCol, nearBeaconCol, nearBeaconW);
                            float3 beaconCol     = max(preF + max(beaconCore - preF, 0.0), max(beaconCore, preF));
                            savedBeaconCol       = beaconCol;
                            savedBeaconAdd       = max(beaconCol - preF, 0.0);
                            float3 beaconBase    = (isSkyDepth || hdrLum < preLum) ? preF : normalFwdCol;
                            hdr = lerp(beaconBase, beaconCol, beaconW);
                            }
                        }
                    }
                }
            }
        }
        if (isFwdOverlayHand) {
            // w80: Deterministic sun-elevation hand scaling against 0.90 (0.20x) neutral exposure (zero flicker/lag).
            float handCal = lerp(2.10, 0.95, dayFwdW);
            hdr *= handCal;
            float hLum = Luminance(hdr);
            if (hLum > 1.20) {
                float roll = (1.20 + (hLum - 1.20) * 0.25) * rcp(hLum);
                hdr *= roll;
            }
        } else if (!isRailRelit && !isOpaqueFwdDrawn && (beaconW <= 0.25) && g_DebugView != 2u) {
            bool doDetailPost = true;
            if (g_GbufSize.x > 1u && g_GbufSize.y > 1u) {
                int2   gpChk = UvToGbufPx(sampleUv);
                float  dChk  = g_Depth0.Load(int3(gpChk, 0));
                float4 c1Chk = g_Color1.Load(int3(gpChk, 0));
                float4 c3Chk = g_Color3.Load(int3(gpChk, 0));
                uint   pfChk = uint(round(c1Chk.a * 255.0));
                const uint kSkipD = MAT_EMISSIVE_TIER_MASK | MAT_FLAG_SKY_UNLIT | MAT_FLAG_FIRST_PERSON_HAND |
                                    MAT_FLAG_FOLIAGE_CUTOUT | MAT_FLAG_WATER_TRANSMISSIVE;
                doDetailPost = !IsFarSkyDepth(dChk) && ((pfChk & kSkipD) == 0u) && (c3Chk.a <= 0.5) &&
                               (g_Color7.SampleLevel(g_PointClamp, sampleUv, 0).a <= 0.1);
            }
            if (doDetailPost) {
                float3 preGlowDetail = hdr;
                hdr = ApplyTexelSnapAndNormalRelief(sampleUv, hdr);
                // WO-020: Stage D Bayer lighting crush (exempt glowing firefly halos so they never get stepped rings!)
                if (g_DebugView == 0u && (g_Flags & FINAL_POST_FLAG_BAYER_CRUSH) != 0u) {
                    hdr = ApplyStageDBayerCrush(sampleUv, hdr);
                }
                if (fwdGlowKeepW > 0.001) {
                    hdr = lerp(hdr, preGlowDetail, fwdGlowKeepW);
                }
            }
        }

        // BedrockLOD Post-DLSS Native-Resolution Compositing (zero DLSS-RR marbling)
        // + Silhouette Fringe Decontamination + Shared Physical Atmosphere + Volumetric LOD Godrays
        if ((g_Flags & POST_FLAG_HAS_BEDROCK_LOD) != 0u && g_DebugView == 0u && !isFwdOverlayHand && !isSelOutlinePx && !isOpaqueFwdDrawn) {
            const bool hasNatGbD = ((g_Flags & POST_FLAG_HAS_NATIVE_GBUF) != 0u);
            float rawNatD = hasNatGbD
                ? g_NativeDepth.Load(int3(px, 0))
                : g_Depth0.SampleLevel(g_PointClamp, sampleUv, 0);
            bool  natSky  = IsFarSkyDepth(rawNatD);
            float transD  = g_Depth0.SampleLevel(g_PointClamp, sampleUv, 0);
            bool  transSky = IsFarSkyDepth(transD);
            float lodDist = g_LodDepth.Load(int3(px, 0));
            // Post-DLSS lodEdgeDecontaminate pruned (unconditional 5x5 CSPreDlssSkyPad handles pre-DLSS silhouettes cleanly).

            if (lodDist > 1.0) {
                float fadeStart = max(g_LodParams.x, 24.0);
                float fadeEnd   = max(g_LodParams.y, fadeStart + 8.0);
                float maxDist   = max(g_LodParams.z, fadeEnd + 64.0);
                if (!transSky) natSky = false;

                // Check g_Color7 (written by CSTranslucent/CSGlassComposite) so real rendered water,
                // stained glass, copper grates & portals are NEVER overwritten by opaque BedrockLOD terrain!
                // Real ocean water (c7.a in [0.05..0.37]) can extend 1-3 chunks beyond the deeper real seabed
                // (leaving opaqueDepth == sky), so real water MUST ALWAYS block opaque LOD replacement!
                float4 c7Lod         = g_Color7.SampleLevel(g_PointClamp, sampleUv, 0);
                bool   isRealWaterC7 = (c7Lod.a >= 0.05 && c7Lod.a <= 0.37);
                bool   isGlassOverL  = (c7Lod.a > 0.44 && c7Lod.a <= 0.88);
                bool   isBlockLodC7  = isRealWaterC7 || (c7Lod.a > 0.37 && c7Lod.a <= 0.44) || (c7Lod.a > 0.88);

                float  farZ      = (g_DepthInverted != 0u) ? 0.001 : 0.999;
                float3 rayDirP   = normalize(ReconstructRelPos(sampleUv, farZ));
                // Strict hardware-depth handoff + exact per-chunk/per-subchunk live native mask in PSLodTerrain:
                // native chunks ALWAYS win 100%, and PSLodTerrain already clips every loaded native chunk/subchunk
                // before Reverse-Z depth write -> ZERO circular Realms void moat, ZERO near-camera invisible LODs!
                float lodWeight = (!isBlockLodC7 && natSky) ? smoothstep(3.0, 6.0, lodDist) : 0.0;

                if (lodWeight > 0.001) {
                    float4 lodTap       = g_LodColor.Load(int3(px, 0));
                    float3 lodHdr       = max(lodTap.rgb, 0.0);
                    bool   isLodWater   = (lodTap.a < 0.75);
                    bool   isLodEm      = (lodTap.a > 1.25);
                    bool   isLodLitPool = (lodTap.a > 1.08 && !isLodEm);
                    float  fogStart     = max(g_LodFogColor.a, 16.0);
                    float  horT         = smoothstep(maxDist * 0.76, maxDist, lodDist);
                    float3 lodWorld     = g_CamPos.xyz + rayDirP * lodDist;
                    uint   dimIdP       = uint(round(max(g_PostArtC.w, 0.0)));
                    // Strictly cloudless directional atmospheric fog color (forward Mie solar aureole + zenith lift matching ApplyOutdoorFog!)
                    float3 baseFogC = (g_LodFogColor.a > 0.5) ? max(g_LodFogColor.rgb, 0.0) : float3(0.0, 0.0, 0.0);
                    float3 fogCol   = EvalDirectionalLodFogColor(baseFogC, rayDirP, dimIdP);

                    // Pure world-space LOD water reflections (1024x1024 height/color clipmap + blocky world-space clouds)
                    // are rendered directly in BedrockLOD's PSLodTerrain with zero SSR artifacts and zero post-pass overhead!

                    // 2. Painterly Aerial Color Perspective (1:1 parity with indirect_spec.hlsl on distant LOD shadows!)
                    //    Steers genuine shadowed back-sides of daytime LOD trees & cliffs into atmospheric cool slate-blue,
                    //    while exempting sunlit grass, warm red/wood architecture, distant emissives, and night emerald grass!
                    if (dimIdP == 0u && !isLodWater && !isLodEm && !isLodLitPool && g_PostArtA.y > 0.005) {
                        float  dayApW = smoothstep(-0.08, 0.20, g_PostGradeD.w);
                        float  apDist = smoothstep(24.0, 130.0, lodDist);
                        float  rL     = Luminance(lodHdr);
                        float  shBand = 1.0 - smoothstep(0.06, 0.32, rL);
                        float  warmL  = max(smoothstep(0.012, 0.06, lodHdr.r - lodHdr.b * 1.05),
                                            smoothstep(1.22, 1.55, lodHdr.r * rcp(max(lodHdr.g, 1e-4))));
                        float  apW    = apDist * shBand * saturate(g_PostArtA.y * 0.28) * lerp(0.14, 1.0, dayApW) * (1.0 - warmL);
                        float3 skyAtm = max(lerp(baseFogC, g_SkyZenithAndHum.rgb, 0.48), float3(0.03, 0.06, 0.14));
                        float  saL    = max(Luminance(skyAtm), 1e-4);
                        float3 atmHue = skyAtm * (rL * rcp(saL));
                        lodHdr        = lerp(lodHdr, atmHue * float3(0.84, 0.94, 1.18), apW);
                    }

                    // Shared Physical Atmosphere (Rayleigh + Mie g=0.72 + Alpenglow + Analytical Valley Mist)
                    if (dimIdP == 0u && ((g_Flags & (POST_FLAG_PHYSICAL_ATMO | POST_FLAG_VALLEY_MIST | POST_FLAG_ALPENGLOW)) != 0u)) {
                        lodHdr = EvaluatePhysicalAtmosphere(
                            lodHdr, g_CamPos.xyz, lodWorld, lodDist,
                            fogCol, fogStart, max(g_LodParams.w, 0.0),
                            normalize(g_SunDirAndRain.xyz), g_PostGradeD.w, g_SunRadAndMist.rgb, g_SkyZenithAndHum.rgb,
                            saturate(g_SunDirAndRain.w), g_SkyZenithAndHum.w, g_SunRadAndMist.w, 1.0,
                            (g_Flags & POST_FLAG_PHYSICAL_ATMO) != 0u,
                            (g_Flags & POST_FLAG_VALLEY_MIST) != 0u,
                            (g_Flags & POST_FLAG_ALPENGLOW) != 0u
                        );
                        lodHdr = lerp(lodHdr, fogCol, horT);
                    } else {
                        float fogT = clamp(1.0 - exp(-max(lodDist - fogStart, 0.0) * max(g_LodParams.w, 0.0)), 0.0, 0.90);
                        lodHdr = lerp(lodHdr, fogCol, saturate(max(fogT, horT)));
                    }

                    // Apply foreground 0..128m volumetric sun-haze / godray scattering veil (1:1 parity with indirect_spec & translucent_composite!)
                    if ((g_Flags & POST_FLAG_HAS_VOLUMETRIC) != 0u) {
                        float3 volLod = SampleLodVolumetric(sampleUv, lodDist);
                        float  volL   = Luminance(volLod);
                        lodHdr = lodHdr * rcp(1.0 + volL * 0.40) + volLod;
                    }

                    // 5-Step Volumetric Sun Shafts (Godrays) Over Distant LODs using BedrockLOD's Heightfield Clipmap
                    if (dimIdP == 0u && (g_Flags & POST_FLAG_LOD_GODRAYS) != 0u && g_LodClipParams.w > 0.5) {
                        float3 sDirG = normalize(g_SunDirAndRain.xyz);
                        float  sElG  = g_PostGradeD.w;
                        float  cosSG = dot(rayDirP, sDirG);
                        float  rainG = saturate(g_SunDirAndRain.w);
                        if (sElG > 0.01 && cosSG > 0.15 && rainG < 0.85 && sDirG.y > 0.03) {
                            float  marchEnd = min(lodDist, 1400.0);
                            float  marchBeg = min(fadeStart * 0.85, marchEnd * 0.25);
                            if (marchEnd > marchBeg + 24.0) {
                                float xiG   = InterleavedGradientNoise(fragCoord + float2(17.0, 31.0));
                                float clipSz = max(g_LodClipParams.z, 256.0);
                                float2 sunStepXZ = sDirG.xz * rcp(max(length(sDirG.xz), 1e-3));
                                float sunSlope   = sDirG.y * rcp(max(length(sDirG.xz), 1e-3));
                                float shaftAcc   = 0.0;
                                [unroll] for (uint gi = 0u; gi < 5u; ++gi) {
                                    float u = (float(gi) + 0.15 + 0.70 * xiG) * 0.20;
                                    float t = lerp(marchBeg, marchEnd, u * u * 0.60 + u * 0.40);
                                    float3 pW = g_CamPos.xyz + rayDirP * t;
                                    float lit = 1.0;
                                    // 2 shadow-height taps toward sun along heightfield clipmap
                                    [unroll] for (uint si = 0u; si < 2u; ++si) {
                                        float sd = (si == 0u) ? 72.0 : 190.0;
                                        float2 suv = (pW.xz + sunStepXZ * sd - g_LodClipParams.xy) / clipSz;
                                        if (suv.x > 0.01 && suv.x < 0.99 && suv.y > 0.01 && suv.y < 0.99) {
                                            float mh = g_LodHeightClip.SampleLevel(g_LinearClamp, suv, 0) * 1023.0 - 64.0;
                                            if (mh > pW.y + sd * sunSlope + 2.0) lit = 0.0;
                                        }
                                    }
                                    float hWeight = 0.35 + 0.65 * exp(-max(pW.y - 64.0, 0.0) * 0.018);
                                    shaftAcc += lit * hWeight * exp(-t * 0.0012);
                                }
                                float mieG   = EvalHenyeyGreensteinMie(cosSG, 0.72);
                                float lowSun = smoothstep(0.01, 0.10, sElG) * (1.0 - 0.55 * smoothstep(0.32, 0.75, sElG));
                                float3 godCol = g_SunRadAndMist.rgb * lerp(float3(1.00, 0.94, 0.82), float3(1.25, 0.76, 0.42), 1.0 - smoothstep(0.04, 0.28, sElG));
                                float  godAmt = (shaftAcc * 0.20) * saturate(mieG * 0.65) * lowSun * (1.0 - 0.75 * rainG) * 0.11;
                                lodHdr += min(godCol * godAmt, float3(0.20, 0.15, 0.10));
                            }
                        }
                    }

                    // True 3D Cloud-vs-LOD Depth Occlusion (opaque cloud cores only: zero aurora/stars/sky leak over LODs!)
                    if (dimIdP == 0u && natSky) {
                        float4 skyTap = g_Color0.Load(int3(px, 0));
                        if (skyTap.a < -0.5) {
                            float cloudHitT = -skyTap.a;
                            float cloudAltY = clamp(g_LodShadowParams.z, 140.0, 250.0);
                            bool  cloudSight = (g_CamPos.y < cloudAltY) ? (rayDirP.y > 0.015 && lodWorld.y < cloudAltY - 4.0) : (rayDirP.y < -0.015 && lodWorld.y < cloudAltY - 4.0);
                            if (cloudSight && cloudHitT < lodDist - 24.0) {
                                float depthFadeC = smoothstep(cloudHitT + 24.0, cloudHitT + 96.0, lodDist);
                                lodHdr = lerp(lodHdr, max(skyTap.rgb, 0.0), depthFadeC);
                            }
                        }
                    }

                    // Subtle native-resolution DitherTracer Stage D Bayer parity on near solid BedrockLOD
                    // (strictly skips LOD water & emissives -> zero mid-bay speckles or dithered lanterns!)
                    if (g_DebugView == 0u && !isLodWater && !isLodEm && (g_Flags & FINAL_POST_FLAG_BAYER_CRUSH) != 0u && lodDist < 340.0) {
                        float lodLuma = Luminance(lodHdr);
                        if (lodLuma > 0.015) {
                            float lodFadeB = smoothstep(0.015, 0.100, lodLuma) * (1.0 - smoothstep(120.0, 340.0, lodDist)) * 0.28;
                            if (lodFadeB > 0.001) {
                                uint2 bLod = px & 3u;
                                float bValL = kBayer4x4D[(bLod.y << 2u) | bLod.x];
                                float lvL   = max(g_PostGradeB.w, 3.0);
                                float rL    = lodLuma * rcp(1.0 + lodLuma);
                                float pL    = pow(rL, 0.45);
                                float dL    = (bValL - 0.5) * rcp(lvL);
                                float qL    = min(pow(floor(saturate(pL + dL) * lvL + 0.5) * rcp(lvL), 1.0 / 0.45), 0.995);
                                float lqL   = qL * rcp(max(1.0 - qL, 0.005));
                                lodHdr      = lerp(lodHdr, lodHdr * (lqL * rcp(lodLuma)), lodFadeB * (1.0 - 0.50 * smoothstep(0.45, 0.85, pL)));
                            }
                        }
                    }
                    if (natSky && isGlassOverL) {
                        // Composite fogged distant LOD cleanly *behind* stained/clear glass using the exact
                        // Beer-Lambert transmittance RGB packed into c7Lod.rgb by CSGlassComposite!
                        float3 glassTrans        = saturate(c7Lod.rgb);
                        float3 glassReflAndFrame = max(hdr - fogCol * glassTrans, 0.0);
                        float3 lodThroughGlass   = glassReflAndFrame + lodHdr * glassTrans;
                        hdr = lerp(hdr, lodThroughGlass, lodWeight);
                    } else {
                        hdr = lerp(hdr, lodHdr, lodWeight);
                        if (lodWeight > 0.50 && beaconW <= 0.25) {
                            isLodPx         = true;
                            isLodEmissivePx = isLodEm;
                            isLodBlocklitPx = isLodLitPool;
                        }
                    }
                    // A4/B6.3: Restore bright white-cyan BeaconBeam HDR core cleanly on top of blended+fogged LOD terrain
                    // (unattenuated by lodFog), while strictly rejecting wide horizontal forward clouds!
                    if (beaconW > 0.001) {
                        int2 szMax = int2(g_OutSize) - 1;
                        int  hOff  = max(int(g_OutSize.x / 100u), 16); // ~38px at 4K (clears even triple side-by-side beams, hits wide clouds!)
                        int  vOff  = max(int(g_OutSize.y / 120u), 10); // ~18px at 4K (verifies vertical beam continuity)
                        float3 cAdd  = abs(g_SrcColor5.Load(int3(px, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, sampleUv, 0).rgb);
                        float  cPeak = max(cAdd.r, max(cAdd.g, cAdd.b));

                        int2   lPx   = clamp(px + int2(-hOff, 0), int2(0, 0), szMax);
                        int2   rPx   = clamp(px + int2( hOff, 0), int2(0, 0), szMax);
                        int2   uPx   = clamp(px + int2(0, -vOff), int2(0, 0), szMax);
                        int2   dPx   = clamp(px + int2(0,  vOff), int2(0, 0), szMax);
                        float2 invSz = rcp(max(float2(g_OutSize), float2(1.0, 1.0)));

                        float3 lAdd  = abs(g_SrcColor5.Load(int3(lPx, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(lPx) + 0.5) * invSz, 0).rgb);
                        float3 rAdd  = abs(g_SrcColor5.Load(int3(rPx, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(rPx) + 0.5) * invSz, 0).rgb);
                        float3 uAdd  = abs(g_SrcColor5.Load(int3(uPx, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(uPx) + 0.5) * invSz, 0).rgb);
                        float3 dAdd  = abs(g_SrcColor5.Load(int3(dPx, 0)).rgb - g_Color0.SampleLevel(g_LinearClamp, (float2(dPx) + 0.5) * invSz, 0).rgb);

                        float lPeak = max(lAdd.r, max(lAdd.g, lAdd.b));
                        float rPeak = max(rAdd.r, max(rAdd.g, rAdd.b));
                        float uPeak = max(uAdd.r, max(uAdd.g, uAdd.b));
                        float dPeak = max(dAdd.r, max(dAdd.g, dAdd.b));

                        bool isNarrowHoriz = (min(lPeak, rPeak) < cPeak * 0.35);
                        bool isVertBeam    = (max(uPeak, dPeak) > cPeak * 0.25);
                        if (isNarrowHoriz && isVertBeam) {
                            float3 beamOverLod = max(hdr, max(hdr + savedBeaconAdd, savedBeaconCol));
                            hdr = lerp(hdr, beamOverLod, beaconW);
                        }
                    }
                }
            }
        }
    }

    if ((g_Flags & POST_FLAG_UNDERWATER_FX) != 0u) {
        if (g_EyeMedium == 1u) {
            float  rawD   = g_Depth0.SampleLevel(g_PointClamp, sampleUv, 0);
            float  linD   = clamp(LinearizeDist(rawD), 0.0, 96.0);
            float  dens   = max(g_UnderwaterFogDens * g_PostGradeB.z, 0.05);
            float3 absorb = exp(-linD * dens * float3(0.055, 0.018, 0.009));
            float  fogT   = (1.0 - exp(-linD * dens * 0.028)) * saturate(g_PostGradeB.z);
            float  vigW   = 1.0 - smoothstep(0.38, 1.08, length(uv - 0.5)) * 0.32;
            hdr           = lerp(hdr * absorb, float3(0.014, 0.085, 0.130), clamp(fogT, 0.0, 0.88)) * vigW;
        } else if (g_EyeMedium == 2u) {
            float rawD = g_Depth0.SampleLevel(g_PointClamp, sampleUv, 0);
            float linD = clamp(LinearizeDist(rawD), 0.0, 12.0);
            hdr        = lerp(hdr, float3(0.85, 0.22, 0.03), clamp(1.0 - exp(-linD * 0.55), 0.0, 0.96));
        }
    }

    if (g_DebugView != 1u && (g_Flags & POST_FLAG_BLOOM) != 0u && g_BloomQuality > 0u) {
        float3 smoothBloom = max(g_BloomTex.SampleLevel(g_LinearClamp, sampleUv, 0).rgb, 0.0);
        if (g_PostArtC.z > 0.005 && g_DebugView == 0u) {
            // 1.2 W3: Hybrid Crisp-Core / Smooth-Glow Bloom (tight sharpened Bayer-stepped bright core + silky smooth outer veil)
            float2 bTexQ   = rcp(max(float2(g_BloomQtrSize), float2(1.0, 1.0)));
            float3 bAvg    = (max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv + float2( bTexQ.x, 0.0), 0.002, 0.998), 0).rgb, 0.0)
                            + max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv - float2( bTexQ.x, 0.0), 0.002, 0.998), 0).rgb, 0.0)
                            + max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv + float2(0.0,  bTexQ.y), 0.002, 0.998), 0).rgb, 0.0)
                            + max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv - float2(0.0,  bTexQ.y), 0.002, 0.998), 0).rgb, 0.0)) * 0.25;
            float3 hotCore = max(smoothBloom + (smoothBloom - bAvg) * 1.45, 0.0);
            float  coreL   = Luminance(hotCore);
            if (coreL > 0.14) {
                float  coreW = smoothstep(0.14, 0.72, coreL) * saturate(g_PostArtC.z * 0.65);
                uint   bIdx  = ((px.y >> 1u) & 3u) * 4u + ((px.x >> 1u) & 3u);
                float  bValC = kBayer4x4D[bIdx];
                float  cNorm = coreL * rcp(1.0 + coreL);
                float  cQ    = min(floor(cNorm * 8.0 + bValC) * (1.0 / 8.0), 0.96);
                float  qLum  = cQ * rcp(max(1.0 - cQ, 0.04));
                float3 qCore = hotCore * (qLum * rcp(max(coreL, 1e-4)));
                smoothBloom  = lerp(smoothBloom, max(smoothBloom * 0.82, qCore * 1.12), coreW);
            }
        }
        hdr += smoothBloom * (0.28 * g_BloomStrength);
        if (g_PostOpticsB.z > 0.01 && g_DebugView == 0u) {
            // Retro 4-axis cross-star highlight glare on ultra-bright beacons/glints/lanterns
            float2 bTex = rcp(max(float2(g_BloomQtrSize), float2(1.0, 1.0)));
            float  gThr = max(g_PostOpticsB.w, 1.0);
            float3 starAcc = float3(0.0, 0.0, 0.0);
            static const float2 kStarOff[4] = { float2(2.0, 0.0), float2(-2.0, 0.0), float2(0.0, 2.0), float2(0.0, -2.0) };
            [unroll] for (uint si = 0u; si < 4u; ++si) {
                float3 t1 = max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv + kStarOff[si] * bTex, 0.002, 0.998), 0).rgb, 0.0);
                float3 t2 = max(g_BloomTex.SampleLevel(g_LinearClamp, clamp(sampleUv + kStarOff[si] * (2.5 * bTex), 0.002, 0.998), 0).rgb, 0.0);
                starAcc += max(t1 - gThr * 0.25, 0.0) * 0.55 + max(t2 - gThr * 0.25, 0.0) * 0.30;
            }
            hdr += min(starAcc * (0.11 * g_PostOpticsB.z), float3(1.8, 1.8, 1.8));
        }
    }

    hdr *= g_Exposure;
    // w55: Scotopic Purkinje Shift strictly gated to true night/pitch-dark caves (reuses wave-uniform maxProbeL!)
    if (g_PostOpticsA.z > 0.01 && g_DebugView == 0u) {
        float pEnvL = 0.0;
        if (WaveIsFirstLane()) {
            float pSkyV = ((g_Flags & POST_FLAG_D3D12_Y_DOWN) != 0u) ? 0.12 : 0.88;
            [unroll] for (uint pi = 0u; pi < 4u; ++pi) {
                float pxU = 0.20 + float(pi) * 0.20;
                pEnvL = max(pEnvL, Luminance(max(g_Color0.SampleLevel(g_LinearClamp, float2(pxU, pSkyV), 0).rgb, 0.0)));
                pEnvL = max(pEnvL, Luminance(max(g_Color0.SampleLevel(g_LinearClamp, float2(pxU, 0.45), 0).rgb, 0.0)));
            }
        }
        pEnvL = WaveReadLaneFirst(pEnvL);
        float nightOnlyW = 1.0 - smoothstep(0.025, 0.095, pEnvL);
        if (nightOnlyW > 0.01) {
            float pLum = Luminance(hdr);
            float pThr = clamp(g_PostOpticsA.w * 0.55, 0.008, 0.040);
            float rodW = (1.0 - smoothstep(pThr * 0.25, pThr * 2.0, pLum)) * saturate(g_PostOpticsA.z * 0.30) * nightOnlyW;
            float3 rodCol = float3(pLum * 0.84, pLum * 0.96, pLum * 1.14);
            hdr = lerp(hdr, rodCol, rodW);
        }
    }
    float tGrade = g_BiomeGradeParams.x + g_PostGradeD.x;
    float gTint  = g_PostGradeC.w;
    if (abs(tGrade) > 1e-4 || abs(gTint) > 1e-4 || abs(g_BiomeGradeParams.y - 1.0) > 1e-4) {
        float lumGrade = dot(hdr, float3(0.2126, 0.7152, 0.0722));
        hdr = max(lerp(float3(lumGrade, lumGrade, lumGrade), hdr, g_BiomeGradeParams.y), 0.0);
        hdr *= float3(
            max(1.0 + tGrade * 0.25 - gTint * 0.12, 0.5),
            max(1.0 + tGrade * 0.03 + gTint * 0.22, 0.5),
            max(1.0 - tGrade * 0.28 - gTint * 0.12, 0.5)
        );
    }
    float  rOff    = max(g_PostGradeB.y, 0.50);
    if (abs(rOff - 1.0) > 1e-4) {
        float lHdr = Luminance(hdr);
        hdr *= rcp(max(1.0 + lHdr * (rOff - 1.0) * 0.08, 0.25));
    }
    float3 srgb    = pow(max(ToneMapSelect(hdr), 0.0), 1.04 * max(g_PostGradeA.y, 0.50));
    float  lowC    = clamp(g_PostGradeC.y, 0.60, 1.50);
    if (abs(lowC - 1.0) > 1e-3) {
        float loMask = 1.0 - smoothstep(0.0, 0.55, Luminance(srgb));
        srgb = lerp(srgb, pow(max(srgb, 1e-5), lowC), loMask);
    }
    srgb           = saturate((srgb - 0.5) * g_PostGradeA.x + 0.5 + g_PostGradeB.x);
    // w78/WO-030: Highlight-tapered selective vibrance + midday chartreuse-to-emerald balance (protects sunlit sand from orange-yellow clipping!)
    float  maxC     = max(srgb.r, max(srgb.g, srgb.b));
    float  minC     = min(srgb.r, min(srgb.g, srgb.b));
    float  curSat   = (maxC > 1e-4) ? ((maxC - minC) / maxC) : 0.0;
    float  vLum     = Luminance(srgb);
    float  hiTaper  = 1.0 - 0.78 * smoothstep(0.40, 0.80, vLum);
    float  vibAmt   = g_PostGradeC.x * (1.0 - curSat) * (1.0 - curSat * 0.35) * hiTaper;
    srgb            = saturate(lerp(vLum.xxx, srgb, max(1.0 + vibAmt, 0.0)));
    if (srgb.g > srgb.b * 1.45 && srgb.r > srgb.b * 1.25 && vLum > 0.38) {
        float ygW = smoothstep(0.38, 0.72, vLum) * saturate((srgb.g - srgb.b * 1.45) * 3.0) * saturate((srgb.r - srgb.b * 1.25) * 3.0);
        srgb.r    = lerp(srgb.r, srgb.r * 0.84 + srgb.b * 0.16, ygW * 0.85);
        srgb.g    = lerp(srgb.g, srgb.g * 0.90 + srgb.b * 0.10, ygW * 0.65);
    }
    float  satTaper = (g_Saturation > 1.0) ? (1.0 + (g_Saturation - 1.0) * hiTaper) : g_Saturation;
    srgb            = saturate(lerp(Luminance(srgb).xxx, srgb, satTaper));
    // 1.2 Wave 2 Post-Tonemap Art Pass: Pixel-Art Hue Shift + Biome Split-Toning + Curated Shadow-Hue Ramp (exempt sky/emissives/hand/distant lights)
    if (g_DebugView == 0u && (g_PostArtA.x > 0.005 || g_PostArtA.y > 0.005 || g_PostArtA.z > 0.005) && g_GbufSize.x > 1u && g_GbufSize.y > 1u) {
        int2   hsGp  = UvToGbufPx(sampleUv);
        float  hsD   = g_Depth0.Load(int3(hsGp, 0));
        uint   hsPf  = uint(round(g_Color1.Load(int3(hsGp, 0)).a * 255.0));
        bool   hsOk  = (isLodPx && !isLodEmissivePx) || (!isLodPx && !IsFarSkyDepth(hsD) && ((hsPf & (MAT_EMISSIVE_TIER_MASK | MAT_FLAG_SKY_UNLIT | MAT_FLAG_FIRST_PERSON_HAND)) == 0u));
        if (hsOk) {
            float  sL     = Luminance(srgb);
            float  dayS   = saturate(smoothstep(-0.08, 0.25, g_PostGradeD.w) + 0.20);
            float  nightS = 1.0 - smoothstep(-0.08, 0.16, g_PostGradeD.w);
            // Protect distant warm lights & artificial torch/lantern pools (both native sub-pixel emitters & LOD lights)
            // from being dragged into cool blue shadow split-toning, hue shift, or indigo shadow-hue quantization!
            float  warmEmitProtect = smoothstep(0.03, 0.15, srgb.r - srgb.b)
                                   * smoothstep(0.02, 0.11, max(srgb.r, srgb.g) - srgb.b)
                                   * smoothstep(0.04, 0.14, sL)
                                   * lerp(0.55, 1.0, nightS);
            if (isLodBlocklitPx) {
                warmEmitProtect = max(warmEmitProtect, lerp(0.45, 0.92, nightS));
            }
            float  lightGuard = 1.0 - saturate(warmEmitProtect);
            float  shW    = (1.0 - smoothstep(0.08, 0.44, sL)) * smoothstep(0.015, 0.08, sL) * lightGuard;
            float  hiW    = smoothstep(0.42, 0.85, sL) * dayS * lightGuard;
            // Guard bright already-warm sand/sandstone/birch highlights so warm hue-shift + split-tone never turn beige sand golden-orange
            float  warmSandGuard = 1.0 - 0.72 * smoothstep(0.48, 0.78, sL)
                                        * saturate((srgb.r - srgb.b) * 3.5)
                                        * saturate((srgb.g - srgb.b) * 3.5);
            // A. Pixel-Art Hue Shift
            if (g_PostArtA.x > 0.005) {
                float3 shMul   = lerp(float3(1.0, 1.0, 1.0), float3(0.76, 0.89, 1.28), saturate(shW * 0.72 * g_PostArtA.x));
                float3 hiMul   = lerp(float3(1.0, 1.0, 1.0), float3(1.06, 1.02, 0.90), saturate(hiW * 0.55 * g_PostArtA.x * warmSandGuard));
                float3 shifted = saturate(srgb * shMul * hiMul);
                float  newL    = max(Luminance(shifted), 1e-4);
                srgb           = saturate(shifted * lerp(1.0, sL * rcp(newL), 0.55));
            }
            // B. Biome-Coordinated Illustrative Split-Toning
            if (g_PostArtA.y > 0.005) {
                float3 bioSh   = max(g_PostArtB.rgb, float3(0.5, 0.5, 0.5));
                float3 bioHi   = lerp(float3(1.04, 1.02, 0.95), float3(0.96, 1.04, 1.10), saturate(0.5 - 0.5 * g_PostArtA.w));
                float  stShW   = saturate(shW * 0.55 * g_PostArtA.y);
                float  stHiW   = saturate(hiW * 0.35 * g_PostArtA.y * warmSandGuard);
                float3 stCol   = saturate(srgb * lerp(float3(1.0, 1.0, 1.0), bioSh, stShW) * lerp(float3(1.0, 1.0, 1.0), bioHi, stHiW));
                float  stL     = max(Luminance(stCol), 1e-4);
                srgb           = saturate(stCol * lerp(1.0, Luminance(srgb) * rcp(stL), 0.65));
            }
            // C. Curated Harmonic Shadow-Hue Quantization (steers muddy darks cleanly into 4 crisp harmonic shadow anchors)
            if (g_PostArtA.z > 0.005 && sL > 0.015 && sL < 0.36 && lightGuard > 0.02) {
                float  qW      = (1.0 - smoothstep(0.14, 0.36, sL)) * smoothstep(0.015, 0.06, sL) * saturate(g_PostArtA.z * 0.42) * lightGuard;
                float3 nC      = srgb * rcp(max(length(srgb), 1e-4));
                static const float3 kAnchors[4] = {
                    float3(0.32, 0.64, 0.70), // deep pine-teal
                    float3(0.38, 0.48, 0.79), // slate-indigo
                    float3(0.72, 0.54, 0.44), // warm umber
                    float3(0.58, 0.42, 0.70)  // plum-violet
                };
                float3 bestA = kAnchors[1];
                float  bestD = -1.0;
                [unroll] for (uint ai = 0u; ai < 4u; ++ai) {
                    float dA = dot(nC, kAnchors[ai]);
                    if (dA > bestD) { bestD = dA; bestA = kAnchors[ai]; }
                }
                float3 qCol    = bestA * (Luminance(srgb) * rcp(max(Luminance(bestA), 1e-4)));
                srgb           = saturate(lerp(srgb, qCol, qW));
            }
        }
    }
    float  vig     = 1.0 - smoothstep(0.48, 1.18, length(uv - 0.5)) * saturate(0.08 + g_PostGradeA.w);
    srgb          *= vig;

    float  dither   = (InterleavedGradientNoise(fragCoord) - 0.5) / 255.0;
    float3 finalCol = saturate(srgb + dither);

    if (isSelOutlinePx && g_DebugView == 0u) {
        uint selMode = (g_Flags >> 11u) & 3u;
        if (selMode != 3u) {
            int2 maxPx = int2(g_OutSize) - 1;
            int2 pI    = int2(px);
            float3 nL = g_SelOutlineSnap.Load(int3(clamp(pI + int2(-2,  0), 0, maxPx), 0)).rgb;
            float3 nR = g_SelOutlineSnap.Load(int3(clamp(pI + int2( 2,  0), 0, maxPx), 0)).rgb;
            float3 nU = g_SelOutlineSnap.Load(int3(clamp(pI + int2( 0, -2), 0, maxPx), 0)).rgb;
            float3 nD = g_SelOutlineSnap.Load(int3(clamp(pI + int2( 0,  2), 0, maxPx), 0)).rgb;
            bool allIn = (nL.r > 120.0 && nL.g > 120.0 && nL.b > 120.0) &&
                         (nR.r > 120.0 && nR.g > 120.0 && nR.b > 120.0) &&
                         (nU.r > 120.0 && nU.g > 120.0 && nU.b > 120.0) &&
                         (nD.r > 120.0 && nD.g > 120.0 && nD.b > 120.0);
            if (!allIn) {
                if (selMode == 0u) {
                    float  bgL     = Luminance(finalCol);
                    float3 lineCol = (bgL > 0.42) ? float3(0.03, 0.03, 0.04) : float3(0.98, 0.99, 1.00);
                    finalCol       = lerp(finalCol, lineCol, (bgL > 0.42) ? 0.90 : 0.92);
                } else if (selMode == 1u) {
                    finalCol = lerp(finalCol, float3(1.0, 1.0, 1.0), 0.92);
                } else if (selMode == 2u) {
                    finalCol = lerp(finalCol, float3(0.0, 0.0, 0.0), 0.85);
                }
            } else {
                float  bgL = Luminance(finalCol);
                finalCol   = lerp(finalCol, (bgL > 0.55) ? float3(0.08, 0.08, 0.10) : float3(0.95, 0.97, 1.00), 0.07);
            }
        }
    }
    if ((g_Flags & POST_FLAG_VERSION_BADGE) != 0u) {
        finalCol = ApplyVersionBadge(finalCol, fragCoord);
    }

    g_OutColor5[px] = float4(finalCol, 1.0);
}
