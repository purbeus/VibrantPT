// ============================================================================
// VibrantPT Phase 5C — Exact Sub-Pixel Native-4K -> DLSS Internal G-Buffer Downsample
// Shader Model: cs_6_5
// Entry Point:  CSSimpleGbufDownsample
// Extracts exact 2x2 / 3x3 sub-pixel (subOx, subOy) from SimpleGBufferFrontend's
// native-resolution unjittered Reverse-Z G-buffer into DLSS-RR internal resolution,
// and generates exact rotational infinite-distance sky motion vectors on sky pixels.
// ============================================================================

cbuffer SimpleDownsampleCB : register(b0) {
    row_major float4x4 g_InvViewProj;
    row_major float4x4 g_PrevViewProj;
    uint2              g_SrcSize;
    uint2              g_DstSize;
    uint               g_SubOx;
    uint               g_SubOy;
    uint               g_UseExactSubPx;
    uint               g_Pad0;
};

Texture2D<float4> g_SrcC1    : register(t0); // Linear albedo + matFlags
Texture2D<float4> g_SrcC2    : register(t1); // F0 + roughness
Texture2D<float4> g_SrcC3    : register(t2); // World normal + band
Texture2D<float2> g_SrcC4    : register(t3); // Unjittered UV motion vector
Texture2D<float>  g_SrcDepth : register(t4); // Reverse-Z D32_FLOAT

RWTexture2D<unorm float4> g_DstC1    : register(u0);
RWTexture2D<unorm float4> g_DstC2    : register(u1);
RWTexture2D<float4>       g_DstC3    : register(u2);
RWTexture2D<float2>       g_DstC4    : register(u3);
RWTexture2D<float>        g_DstDepth : register(u4);

[numthreads(8, 8, 1)]
void CSSimpleGbufDownsample(uint3 tid : SV_DispatchThreadID) {
    uint2 dstPx = tid.xy;
    if (dstPx.x >= g_DstSize.x || dstPx.y >= g_DstSize.y) {
        return;
    }

    uint2  intScale = max(g_SrcSize / max(g_DstSize, uint2(1u, 1u)), uint2(1u, 1u));
    float2 scaleF   = float2(g_SrcSize) / float2(max(g_DstSize, uint2(1u, 1u)));
    uint2  srcPx    = (g_UseExactSubPx != 0u)
        ? min(dstPx * intScale + uint2(g_SubOx, g_SubOy), g_SrcSize - 1u)
        : min(uint2((float2(dstPx) + 0.5f) * scaleF), g_SrcSize - 1u);

    float depth = g_SrcDepth.Load(int3(srcPx, 0));
    if (depth <= 1e-6f) {
        // Exact analytical infinite-distance rotational sky motion vectors + neutral DLSS-RR sky guides
        float2 currUv = (float2(srcPx) + 0.5f) / float2(g_SrcSize);
        float2 ndc    = float2(currUv.x * 2.0f - 1.0f, 1.0f - currUv.y * 2.0f);
        float4 relH   = mul(float4(ndc, 0.001f, 1.0f), g_InvViewProj);
        float3 skyDir = normalize(relH.xyz * ((abs(relH.w) > 1e-6f) ? rcp(relH.w) : 1.0f));
        float4 prevC  = mul(float4(skyDir, 0.0f), g_PrevViewProj);
        float2 skyMv  = float2(0.0f, 0.0f);
        if (prevC.w > 1e-5f) {
            float2 prevNdc = prevC.xy * rcp(prevC.w);
            float2 prevUv  = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
            float2 candMv  = prevUv - currUv;
            if (!any(isnan(candMv)) && !any(isinf(candMv))) skyMv = candMv;
        }
        g_DstC1[dstPx]    = float4(1.0f, 1.0f, 1.0f, 0.0f);
        g_DstC2[dstPx]    = float4(0.04f, 0.04f, 0.04f, 1.0f);
        g_DstC3[dstPx]    = float4(-skyDir, 0.0f);
        g_DstC4[dstPx]    = skyMv;
        g_DstDepth[dstPx] = 0.0f;
        return;
    }

    g_DstC1[dstPx]    = g_SrcC1.Load(int3(srcPx, 0));
    g_DstC2[dstPx]    = g_SrcC2.Load(int3(srcPx, 0));
    g_DstC3[dstPx]    = g_SrcC3.Load(int3(srcPx, 0));
    g_DstC4[dstPx]    = g_SrcC4.Load(int3(srcPx, 0));
    g_DstDepth[dstPx] = depth;
}
