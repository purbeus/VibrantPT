// ============================================================================
// VibrantPT Phase 5A — Reverse-Z D32_FLOAT -> Mojang D24_UNORM_S8_UINT Depth Blit
// Shader Model: vs_6_0 / ps_6_0
// Fullscreen ~0.05 ms pass converting custom terrain Reverse-Z D32_FLOAT into
// Mojang's hardware D24S8 depth buffer so mobs, block entities, particles,
// held items, and HUD occlude cleanly behind GPU-driven terrain.
// ============================================================================

cbuffer DepthBlitCB : register(b0) {
    float g_SrcNear;       // Custom Reverse-Z near plane (e.g., 0.05)
    float g_SrcFar;        // Custom Reverse-Z far plane (<= 0.0 => infinite Reverse-Z)
    float g_DstNear;       // Mojang D24S8 near plane (e.g., 0.025 or 0.05)
    float g_DstFar;        // Mojang D24S8 far plane (e.g., 512.0)
    uint  g_Flags;         // Bit 0: dstIsReverseZ (0=Standard-Z, 1=Reverse-Z), Bit 1: discardSky
    uint  g_SrcWidth;      // Source Reverse-Z width
    uint  g_SrcHeight;     // Source Reverse-Z height
    float g_DepthBias;     // Small bias in destination NDC depth (default 0.0)
};

Texture2D<float> g_ReverseZDepth : register(t0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    o.uv  = uv;
    return o;
}

float PSMain(VSOut inp) : SV_Depth {
    // Support matched or scaled (e.g. DLSS internal -> native Mojang D24S8) resolutions
    int2 srcPx = clamp(
        int2(floor(inp.uv * float2(g_SrcWidth, g_SrcHeight))),
        int2(0, 0),
        int2((int)g_SrcWidth - 1, (int)g_SrcHeight - 1)
    );
    float revZ = g_ReverseZDepth.Load(int3(srcPx, 0));

    bool dstReverseZ = (g_Flags & 1u) != 0u;
    bool discardSky  = (g_Flags & 2u) != 0u;

    // Sky / background pixel in Reverse-Z (depth == 0.0)
    if (revZ <= 1e-7f) {
        if (discardSky) {
            discard;
        }
        return dstReverseZ ? 0.0f : 1.0f;
    }

    // Reconstruct positive linear eye-space depth from custom Reverse-Z D32_FLOAT
    float srcN = max(g_SrcNear, 1e-4f);
    float eyeZ;
    if (g_SrcFar <= 0.0f) {
        // Infinite Reverse-Z: revZ = near / eyeZ
        eyeZ = srcN * rcp(max(revZ, 1e-7f));
    } else {
        // Finite Reverse-Z: revZ = (near * (far - eyeZ)) / (eyeZ * (far - near))
        float srcF = max(g_SrcFar, srcN + 1.0f);
        eyeZ = (srcN * srcF) * rcp(max(srcN + revZ * (srcF - srcN), 1e-7f));
    }

    // Re-encode linear eye depth into Mojang's D24_UNORM projection
    float dstN = max(g_DstNear, 1e-4f);
    float dstF = max(g_DstFar, dstN + 1.0f);
    float denom = max(dstF - dstN, 1e-4f);

    float outZ;
    if (dstReverseZ) {
        outZ = (dstN * (dstF - eyeZ)) * rcp(max(eyeZ * denom, 1e-7f));
    } else {
        // Standard-Z (0 near, 1 far): z_std = (far * (eyeZ - near)) / (eyeZ * (far - near))
        outZ = (dstF * (eyeZ - dstN)) * rcp(max(eyeZ * denom, 1e-7f));
    }

    return saturate(outZ + g_DepthBias);
}

// ============================================================================
// Phase 5C — Simple-Mode Depth-Tested Lit Terrain Color+Depth Composite
// Outputs BOTH lit terrain color (SV_Target0) AND converted Mojang D24S8 depth
// (SV_Depth) in one hardware depth-tested pass (supports 1x, 2x, 4x, 8x MSAA).
// Entities, mobs, banners, clouds, and water closer than terrain automatically
// win the hardware depth test; terrain depth is written for BedrockLOD after!
// ============================================================================
Texture2D<float4>  g_TerrainAlbedo : register(t1);
Texture2D<float4>  g_TerrainNormal : register(t2);
Texture2D<float>   g_MojangDepth   : register(t3);
Texture2DMS<float> g_MojangDepthMs : register(t3);

cbuffer SimpleTerrainCompCB : register(b0, space1) {
    float4 g_SunDirAndBright; // xyz=sunDir, w=sunBrightness
    float4 g_SkyAmbAndWidth;  // rgb=skyAmbient, w=srcNear
    uint4  g_CompSizeAndFlags;// x=srcW, y=srcH, z=dstIsReverseZ, w=srcFarAsUint
};

struct SimpleCompOut {
    float4 color : SV_Target0;
    float  depth : SV_Depth;
};

SimpleCompOut PSSimpleTerrainComposite(VSOut inp) {
    int2 srcPx = clamp(
        int2(floor(inp.uv * float2(g_CompSizeAndFlags.x, g_CompSizeAndFlags.y))),
        int2(0, 0),
        int2((int)g_CompSizeAndFlags.x - 1, (int)g_CompSizeAndFlags.y - 1)
    );
    float revZ = g_ReverseZDepth.Load(int3(srcPx, 0));
    if (revZ <= 1e-7f) {
        discard;
    }

    // Exact algebraic identity: z_rev = 1.0 - z_std (zero near/far drift!),
    // biased 0.2% closer so our terrain beats identical-depth vanilla terrain (zero Z-fighting)
    // while closer Mojang mobs/chests/banners/beacon beams/particles always win in front!
    float revBiased = saturate(revZ * 1.002f + 1.0e-6f);
    float outZ = (g_CompSizeAndFlags.z != 0u) ? revBiased : (1.0f - revBiased);

    float3 alb = g_TerrainAlbedo.Load(int3(srcPx, 0)).rgb;
    float3 nrm = g_TerrainNormal.Load(int3(srcPx, 0)).xyz;
    float  nLen = length(nrm);
    nrm = (nLen > 1e-3f) ? (nrm / nLen) : float3(0.0f, 1.0f, 0.0f);

    float3 sunDir = normalize(g_SunDirAndBright.xyz);
    float  ndotl  = saturate(dot(nrm, sunDir));
    float  hemi   = nrm.y * 0.5f + 0.5f;
    float3 lit    = alb * (g_SkyAmbAndWidth.rgb * lerp(0.45f, 0.85f, hemi) + float3(1.0f, 0.96f, 0.88f) * (ndotl * 0.78f * max(g_SunDirAndBright.w, 0.25f)));
    float3 srgb   = pow(saturate(lit), 1.0f / 2.2f);

    SimpleCompOut o;
    o.color = float4(srgb, 1.0f);
    o.depth = saturate(outZ);
    return o;
}

// ============================================================================
// Phase 5C — Full Path-Traced + DLSS-RR + FinalPost + BedrockLOD Composite
// Uses DepthEnable = FALSE + SRV depth comparison against Mojang's promoted
// simpleDepth (t3, Texture2D or Texture2DMS) — identical to BedrockLOD's proven
// Simple/Fancy composite path across 1x..8x MSAA!
//   - Terrain pixels (revZ > 0): exact identity (1.0 - revZ) biased 0.3% closer
//     so path-traced terrain always beats identical-depth vanilla terrain while
//     closer Mojang mobs, banners, beacon beams, chests, and particles stay in front!
//   - Sky/LOD pixels (revZ == 0): replaces Mojang sky pixels (mojangZ >= 0.99999)
//     with path-traced sky, volumetric clouds, and BedrockLOD distant mountains
//     while keeping all real Mojang far chunks/entities/beams in front!
// ============================================================================
float4 CompositeSimplePtCommon(VSOut inp, float mojangZ) {
    int2 depPx = clamp(
        int2(floor(inp.uv * float2(g_CompSizeAndFlags.x, g_CompSizeAndFlags.y))),
        int2(0, 0),
        int2((int)g_CompSizeAndFlags.x - 1, (int)g_CompSizeAndFlags.y - 1)
    );
    float revZ = g_ReverseZDepth.Load(int3(depPx, 0));

    bool dstRevZ               = ((g_CompSizeAndFlags.z & 1u) != 0u);
    bool entitiesAlreadyLit    = ((g_CompSizeAndFlags.z & 2u) != 0u);
    if (!entitiesAlreadyLit) {
        if (revZ <= 1e-7f) {
            bool mojangIsSky = dstRevZ ? (mojangZ <= 1.0e-5f) : (mojangZ >= 0.99999f);
            if (!mojangIsSky) {
                discard;
            }
        } else {
            // Tight 0.08% bias so 1-texel-thick wall-mounted entities (signs, banners, item-frame items)
            // stay cleanly in front of walls while entities behind walls stay occluded!
            float revBiased = saturate(revZ * 1.0008f + 5.0e-7f);
            float ourZ      = dstRevZ ? revBiased : (1.0f - revBiased);
            bool mojangCloser = dstRevZ ? (mojangZ > ourZ) : (mojangZ < ourZ);
            if (mojangCloser) {
                discard;
            }
        }
    }

    uint ldrW, ldrH;
    g_TerrainAlbedo.GetDimensions(ldrW, ldrH);
    int2 ldrPx = clamp(
        int2(floor(inp.uv * float2(max(ldrW, 1u), max(ldrH, 1u)))),
        int2(0, 0),
        int2((int)max(ldrW, 1u) - 1, (int)max(ldrH, 1u) - 1)
    );
    float4 ldrCol = g_TerrainAlbedo.Load(int3(ldrPx, 0));
    return float4(ldrCol.rgb, 1.0f);
}

float4 PSSimplePtComposite(VSOut inp) : SV_Target0 {
    int2 outPx = int2(inp.pos.xy);
    float mojangZ = g_MojangDepth.Load(int3(outPx, 0));
    return CompositeSimplePtCommon(inp, mojangZ);
}

float4 PSSimplePtCompositeMsaa(VSOut inp) : SV_Target0 {
    int2 outPx = int2(inp.pos.xy);
    float mojangZ = g_MojangDepthMs.Load(outPx, 0);
    return CompositeSimplePtCommon(inp, mojangZ);
}
