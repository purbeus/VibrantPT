// ============================================================================
// VibrantPT RR-Free Demodulated Spatiotemporal SVGF Denoiser (cs_6_5)
// Runs strictly between RayQueryLightingPass and CrossVendorUpscaler (FSR/XeSS)
// on GPUs without NVIDIA DLSS-RR. 100% bypassed when DLSS-RR is active.
// ============================================================================

cbuffer PtDenoiseCB : register(b0) {
    uint  g_Width;
    uint  g_Height;
    uint  g_FrameIndex;
    uint  g_Flags;       // bit 0 = resetHistory, bit 1 = depthInverted, bit 2 = isFinalAtrous
    float g_NearPlane;
    float g_FarPlane;
    int   g_StepSize;    // 1, 2, or 4
    float g_PhiColor;
    float g_PhiNormal;
    float g_PhiDepth;
    float g_MaxHistory;
    float g_Pad0;
};

// Shared SRV table (t0..t8)
Texture2D<float4> g_Tex0 : register(t0); // Temporal: colortex0 | Atrous: srcAtrous
Texture2D<float4> g_Tex1 : register(t1); // colortex1 (albedo.rgb, packedFlags.a)
Texture2D<float4> g_Tex2 : register(t2); // colortex3 (normal.rgb, entityFlag.a)
Texture2D<float2> g_Tex3 : register(t3); // colortex4 (motion vectors: prevUv - currUv)
Texture2D<float>  g_Tex4 : register(t4); // depthtex0
Texture2D<float>  g_Tex5 : register(t5); // mod_dlss_roughness
Texture2D<float4> g_Tex6 : register(t6); // prevHistIrrad (rgb=irrad, a=histLen)
Texture2D<float2> g_Tex7 : register(t7); // prevHistMom   (r=mu, g=mu2)
Texture2D<float4> g_Tex8 : register(t8); // prevHistGeo   (rgb=normal, a=signed linearZ)

// Shared UAV table (u0..u3)
RWTexture2D<float4> g_Uav0 : register(u0); // Temporal: currHistIrrad | Atrous: dstTex / colortex0
RWTexture2D<float2> g_Uav1 : register(u1); // Temporal: currHistMom
RWTexture2D<float4> g_Uav2 : register(u2); // Temporal: currHistGeo
RWTexture2D<float4> g_Uav3 : register(u3); // Temporal: atrousA (rgb=irrad/raw, a=variance or <0 bypass)

static const uint kFlagResetHistory = 1u << 0;
static const uint kFlagDepthInv     = 1u << 1;
static const uint kFlagFinalAtrous  = 1u << 2;

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 SanitizeRgb(float3 v, float hi) {
    return float3(
        (isnan(v.x) || isinf(v.x)) ? 0.0 : clamp(v.x, 0.0, hi),
        (isnan(v.y) || isinf(v.y)) ? 0.0 : clamp(v.y, 0.0, hi),
        (isnan(v.z) || isinf(v.z)) ? 0.0 : clamp(v.z, 0.0, hi)
    );
}

float3 SafeNorm(float3 n) {
    const float lenSq = dot(n, n);
    return (lenSq > 1e-6) ? (n * rsqrt(lenSq)) : float3(0.0, 1.0, 0.0);
}

float LinearizeDepth(float d) {
    const bool inv = (g_Flags & kFlagDepthInv) != 0u;
    const float nearP = max(g_NearPlane, 0.01);
    const float farP  = max(g_FarPlane, nearP + 1.0);
    const float denom = inv
        ? max(nearP + d * (farP - nearP), 1e-5)
        : max(farP  - d * (farP - nearP), 1e-5);
    return clamp((nearP * farP) / denom, nearP, farP);
}

float3 DemodAlbedo(float3 alb) {
    return max(alb, float3(0.05, 0.05, 0.05));
}

[numthreads(8, 8, 1)]
void CSPtDenoiseTemporal(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_Width || tid.y >= g_Height) return;
    const int2 p = int2(tid.xy);

    const float4 c0     = g_Tex0.Load(int3(p, 0));
    const float4 c1     = g_Tex1.Load(int3(p, 0));
    const float4 c3     = g_Tex2.Load(int3(p, 0));
    const float  rawDep = g_Tex4.Load(int3(p, 0));
    const float  rough  = g_Tex5.Load(int3(p, 0));

    const uint flags        = (uint)round(saturate(c1.a) * 255.0);
    const uint emissiveTier = flags & 0x0Fu;
    const bool isFoliage    = (flags & 0x10u) != 0u;
    const bool isHand       = (flags & 0x40u) != 0u;
    const bool isSky        = (c0.a < 0.5) || ((flags & 0x80u) != 0u);
    const bool isBypass     = isSky || isHand || (emissiveTier > 0u);

    const float3 rawHdr = SanitizeRgb(c0.rgb, 256.0);
    const float3 currN  = SafeNorm(c3.rgb);
    const float  currZ  = LinearizeDepth(rawDep);
    const bool   isEnt  = (c3.a > 0.5);

    if (isBypass) {
        g_Uav0[p] = float4(0.0, 0.0, 0.0, 0.0);
        g_Uav1[p] = float2(0.0, 0.0);
        g_Uav2[p] = float4(currN, 0.0); // 0.0 depth marks bypass in history
        g_Uav3[p] = float4(rawHdr, isSky ? -2.0 : -1.0);
        return;
    }

    const float3 demodAlb  = DemodAlbedo(c1.rgb);
    const float3 currIrrad = SanitizeRgb(rawHdr / demodAlb, 64.0);
    const float  currLuma  = Luma(currIrrad);

    // 3x3 geometry-consistent spatial moments for variance clamping & frame-1 variance bootstrap
    float3 nbM1   = currIrrad;
    float3 nbM2   = currIrrad * currIrrad;
    float  nbLM1  = currLuma;
    float  nbLM2  = currLuma * currLuma;
    float  nbCnt  = 1.0;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int2 np = clamp(p + int2(dx, dy), int2(0, 0), int2((int)g_Width - 1, (int)g_Height - 1));
            const float4 nc0 = g_Tex0.Load(int3(np, 0));
            const float4 nc1 = g_Tex1.Load(int3(np, 0));
            const uint   nf  = (uint)round(saturate(nc1.a) * 255.0);
            if (nc0.a < 0.5 || (nf & 0xC0u) != 0u || (nf & 0x0Fu) != 0u) continue;

            const float4 nc3 = g_Tex2.Load(int3(np, 0));
            const bool   nEnt = (nc3.a > 0.5);
            if (nEnt != isEnt) continue;
            const float3 nN = SafeNorm(nc3.rgb);
            if (dot(currN, nN) < 0.85) continue;
            const float nZ = LinearizeDepth(g_Tex4.Load(int3(np, 0)));
            if (abs(nZ - currZ) > max(currZ * 0.08, 0.12)) continue;

            const float3 nIrr = SanitizeRgb(SanitizeRgb(nc0.rgb, 256.0) / DemodAlbedo(nc1.rgb), 64.0);
            const float  nL   = Luma(nIrr);
            nbM1  += nIrr;
            nbM2  += nIrr * nIrr;
            nbLM1 += nL;
            nbLM2 += nL * nL;
            nbCnt += 1.0;
        }
    }
    const float invNb = 1.0 / nbCnt;
    const float3 nbMean   = nbM1 * invNb;
    const float3 nbStd    = sqrt(max(nbM2 * invNb - nbMean * nbMean, 0.0));
    const float  nbLMean  = nbLM1 * invNb;
    const float  nbLVar   = max(nbLM2 * invNb - nbLMean * nbLMean, 0.0);

    // Suppress isolated single-sample firefly spikes before accumulating into temporal history
    float3 clampedCurr = currIrrad;
    if (nbCnt >= 4.0) {
        const float3 ffMax = nbMean + max(nbStd * 3.5, float3(0.5, 0.5, 0.5));
        clampedCurr = min(currIrrad, ffMax);
    }

    const bool resetHist = (g_Flags & kFlagResetHistory) != 0u;
    float3 accumIrrad = clampedCurr;
    float2 accumMom   = float2(currLuma, currLuma * currLuma);
    float  histLen    = 1.0;
    float  outVar     = max(nbLVar, 0.35);

    if (!resetHist) {
        const float2 mv      = g_Tex3.Load(int3(p, 0));
        const float2 currUv  = (float2(p) + 0.5) / float2(g_Width, g_Height);
        const float2 prevUv  = currUv + mv;

        if (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0) {
            const float2 prevPos = prevUv * float2(g_Width, g_Height) - 0.5;
            const int2   baseP   = int2(floor(prevPos));
            const float2 f       = saturate(prevPos - float2(baseP));
            const float  bw[4]   = { (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y };
            const int2   bo[4]   = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };

            float3 sumIrr = 0.0;
            float2 sumMom = 0.0;
            float  sumLen = 0.0;
            float  sumW   = 0.0;

            [unroll]
            for (int i = 0; i < 4; ++i) {
                const int2 sp = baseP + bo[i];
                if (sp.x < 0 || sp.y < 0 || sp.x >= (int)g_Width || sp.y >= (int)g_Height) continue;
                const float4 pg = g_Tex8.Load(int3(sp, 0));
                if (pg.a == 0.0) continue; // previous pixel was bypass

                const bool  pEnt = (pg.a < 0.0);
                const float pZ   = abs(pg.a);
                if (pEnt != isEnt) continue;
                if (dot(currN, SafeNorm(pg.rgb)) < 0.88) continue;
                if (abs(pZ - currZ) > max(currZ * 0.10, 0.15)) continue;

                const float4 pi = g_Tex6.Load(int3(sp, 0));
                if (pi.a < 0.5) continue;
                const float2 pm = g_Tex7.Load(int3(sp, 0));
                const float  w  = bw[i];
                sumIrr += pi.rgb * w;
                sumMom += pm * w;
                sumLen += pi.a * w;
                sumW   += w;
            }

            if (sumW > 1e-3) {
                const float  invW     = 1.0 / sumW;
                float3       prevIrr  = SanitizeRgb(sumIrr * invW, 64.0);
                const float2 prevMom  = sumMom * invW;
                const float  prevLen  = sumLen * invW;

                // Cap history shorter on dynamic entities, smooth glossy reflections, and foliage
                const float roughCap = lerp(5.0, g_MaxHistory, smoothstep(0.08, 0.28, rough));
                const float maxLen   = isEnt ? 6.0 : (isFoliage ? min(10.0, roughCap) : roughCap);
                histLen = min(prevLen + 1.0, maxLen);

                // Neighborhood variance clip prevents ghosting on torch edits / moving doors / entities
                if (nbCnt >= 4.0) {
                    const float  clipK = isEnt ? 1.5 : 2.75;
                    const float3 pad   = max(nbStd * clipK, float3(0.12, 0.12, 0.12));
                    prevIrr = clamp(prevIrr, max(0.0, nbMean - pad), nbMean + pad);
                }

                const float alphaC = max(1.0 / histLen, isEnt ? 0.18 : 0.06);
                const float alphaM = max(1.0 / histLen, 0.18);
                accumIrrad = lerp(prevIrr, clampedCurr, alphaC);
                accumMom   = lerp(prevMom, float2(currLuma, currLuma * currLuma), alphaM);
                const float tempVar = max(0.0, accumMom.y - accumMom.x * accumMom.x);
                outVar = (histLen < 4.0) ? max(tempVar, nbLVar * (1.0 - 0.2 * histLen)) : tempVar;
            }
        }
    }

    g_Uav0[p] = float4(accumIrrad, histLen);
    g_Uav1[p] = accumMom;
    g_Uav2[p] = float4(currN, isEnt ? -currZ : currZ);
    g_Uav3[p] = float4(accumIrrad, outVar);
}

[numthreads(8, 8, 1)]
void CSPtDenoiseAtrous(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_Width || tid.y >= g_Height) return;
    const int2  p       = int2(tid.xy);
    const bool  isFinal = (g_Flags & kFlagFinalAtrous) != 0u;
    const float4 center = g_Tex0.Load(int3(p, 0));

    // Lossless bypass for sky (-2.0) and emissive/hand (-1.0)
    if (center.a < -0.5) {
        if (isFinal) {
            g_Uav0[p] = float4(center.rgb, (center.a < -1.5) ? 0.0 : 1.0);
        } else {
            g_Uav0[p] = center;
        }
        return;
    }

    const float4 c1     = g_Tex1.Load(int3(p, 0));
    const float4 c3     = g_Tex2.Load(int3(p, 0));
    const float  cZ     = LinearizeDepth(g_Tex4.Load(int3(p, 0)));
    const float  rough  = g_Tex5.Load(int3(p, 0));
    const float3 cN     = SafeNorm(c3.rgb);
    const bool   cEnt   = (c3.a > 0.5);
    const float  cLuma  = Luma(center.rgb);

    // 3x3 filtered variance estimate for stable edge-stopping
    float varEst = center.a;
    {
        float vSum = center.a * 4.0;
        float vW   = 4.0;
        static const int2 kOff4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        [unroll]
        for (int vi = 0; vi < 4; ++vi) {
            const int2 vp = clamp(p + kOff4[vi], int2(0, 0), int2((int)g_Width - 1, (int)g_Height - 1));
            const float vv = g_Tex0.Load(int3(vp, 0)).a;
            if (vv >= 0.0) {
                vSum += vv;
                vW   += 1.0;
            }
        }
        varEst = vSum / vW;
    }

    // Tighten luminance stopping on glossy/mirror surfaces so sharp reflections stay crisp
    const float phiC   = lerp(0.55, g_PhiColor, smoothstep(0.08, 0.28, rough));
    const float sigmaL = max(sqrt(max(varEst, 1e-6)) * phiC + 0.035, 0.035);
    const float sigmaZ = max(cZ * g_PhiDepth * float(g_StepSize), 0.025);

    static const float kK[3] = { 0.5, 1.0, 0.5 };
    float3 sumC   = center.rgb;
    float  sumV   = center.a;
    float  sumW   = 1.0;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int2 np = p + int2(dx, dy) * g_StepSize;
            if (np.x < 0 || np.y < 0 || np.x >= (int)g_Width || np.y >= (int)g_Height) continue;

            const float4 nSrc = g_Tex0.Load(int3(np, 0));
            if (nSrc.a < -0.5) continue;

            const float4 nc3 = g_Tex2.Load(int3(np, 0));
            if ((nc3.a > 0.5) != cEnt) continue;

            const float3 nN = SafeNorm(nc3.rgb);
            const float  nDot = max(0.0, dot(cN, nN));
            if (nDot < 0.70) continue; // strict Minecraft 90-degree block corner stop

            const float nZ = LinearizeDepth(g_Tex4.Load(int3(np, 0)));
            const float wN = pow(nDot, g_PhiNormal);
            const float wZ = exp(-abs(cZ - nZ) / sigmaZ);
            const float wL = exp(-abs(cLuma - Luma(nSrc.rgb)) / sigmaL);
            const float w  = kK[dx + 1] * kK[dy + 1] * wN * wZ * wL;

            sumC += nSrc.rgb * w;
            sumV += nSrc.a * (w * w);
            sumW += w;
        }
    }

    const float  invW     = 1.0 / max(sumW, 1e-6);
    const float3 outIrrad = SanitizeRgb(sumC * invW, 64.0);
    const float  outVar   = max(0.0, sumV * (invW * invW));

    if (isFinal) {
        const float3 demodAlb = DemodAlbedo(c1.rgb);
        const float3 finalHdr = SanitizeRgb(outIrrad * demodAlb, 256.0);
        g_Uav0[p] = float4(finalHdr, 1.0);
    } else {
        g_Uav0[p] = float4(outIrrad, outVar);
    }
}
