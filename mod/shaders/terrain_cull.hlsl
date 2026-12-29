// ============================================================================
// VibrantPT Phase 5A — GPU-Driven Terrain Frustum + Hi-Z Culling & Hi-Z Builder
// Shader Model: cs_6_5
// Entry Points:
//   - CSCullChunks : Frustum + previous-frame Reverse-Z Hi-Z occlusion culling
//                    emitting D3D12_DRAW_ARGUMENTS into AppendStructuredBuffer
//   - CSBuildHiZ   : Conservative min-depth Reverse-Z Hi-Z mip pyramid generator
// ============================================================================

struct SubchunkGpuDesc {
    float3 origin;      // World-space min corner (cx*16, cy*16, cz*16)
    uint   quadOffset;  // First TerrainQuad index in persistent arena
    uint   quadCount;   // Active quad count in this subchunk (0 = empty/inactive)
    uint   flags;       // Bit 0: active, Bit 1: cutout, Bit 2: water, Bit 3: customFallback
    float  boundsMinY;  // Tight local Y min [0..16]
    float  boundsMaxY;  // Tight local Y max [0..16]
};

// Matches IndirectDrawCmd (20 bytes: 1 root constant + D3D12_DRAW_ARGUMENTS) for ExecuteIndirect.
// D3D12 SV_VertexID always starts at 0 (ignores StartVertexLocation), so subchunkSlot is bound via b1.
struct DrawArguments {
    uint SubchunkSlot;
    uint VertexCountPerInstance;
    uint InstanceCount;
    uint StartVertexLocation;
    uint StartInstanceLocation;
};

// ============================================================================
// CSCullChunks Bindings (space0)
// ============================================================================
cbuffer TerrainCullCB : register(b0, space0) {
    row_major float4x4 g_ViewProj;      // Current camera-relative world -> clip (Reverse-Z)
    row_major float4x4 g_PrevViewProj;  // Previous camera-relative world -> clip (Reverse-Z)
    float4             g_FrustumPlanes[6]; // Camera-relative world-space inward planes (nx, ny, nz, d)
    float4             g_CameraPos;     // xyz = current world camera pos, w = nearPlane
    float4             g_PrevCameraPos; // xyz = previous world camera pos, w = farPlane
    uint2              g_HiZSize;       // Previous Hi-Z mip 0 dimensions (width, height)
    uint               g_HiZMipCount;   // Total mip levels in g_PrevHiZ
    uint               g_SubchunkCount; // Active high-water mark of SubchunkGpuDesc slots
    uint               g_EnableHiZ;     // 1 = enable previous-frame Hi-Z occlusion culling
    float              g_HiZDepthBias;  // Conservative depth bias in Reverse-Z NDC (e.g., 0.0005)
    float              g_MaxDrawDistSq; // Squared max draw distance in blocks (0 = unlimited)
    uint               g_CullFlags;     // Bit 0: skip empty, Bit 1: bypass frustum (debug)
};

StructuredBuffer<SubchunkGpuDesc>     g_Subchunks     : register(t0, space0);
Texture2D<float>                      g_PrevHiZ       : register(t1, space0);
AppendStructuredBuffer<DrawArguments> g_VisibleDraws  : register(u0, space0);

bool IsAabbInsideFrustum(float3 bmin, float3 bmax) {
    [unroll]
    for (uint i = 0u; i < 6u; ++i) {
        float4 p = g_FrustumPlanes[i];
        // Choose positive vertex along plane normal for conservative AABB-vs-halfspace test.
        float3 pv = float3(
            (p.x >= 0.0f) ? bmax.x : bmin.x,
            (p.y >= 0.0f) ? bmax.y : bmin.y,
            (p.z >= 0.0f) ? bmax.z : bmin.z
        );
        if (dot(p.xyz, pv) + p.w < 0.0f) {
            return false;
        }
    }
    return true;
}

bool IsOccludedByPrevHiZ(float3 worldMin, float3 worldMax) {
    if (g_EnableHiZ == 0u || g_HiZSize.x == 0u || g_HiZSize.y == 0u || g_HiZMipCount == 0u) {
        return false;
    }

    // Transform all 8 AABB corners into previous frame's camera-relative clip space.
    float3 relMin = worldMin - g_PrevCameraPos.xyz;
    float3 relMax = worldMax - g_PrevCameraPos.xyz;

    float2 uvMin = float2(1.0f, 1.0f);
    float2 uvMax = float2(0.0f, 0.0f);
    float  maxRevZ = 0.0f; // Reverse-Z: larger Z = closer to camera

    [unroll]
    for (uint c = 0u; c < 8u; ++c) {
        float3 corner = float3(
            ((c & 1u) != 0u) ? relMax.x : relMin.x,
            ((c & 2u) != 0u) ? relMax.y : relMin.y,
            ((c & 4u) != 0u) ? relMax.z : relMin.z
        );
        float4 clip = mul(float4(corner, 1.0f), g_PrevViewProj);
        // If any corner crosses or is behind the previous near plane, stay conservative (visible).
        if (clip.w <= max(g_CameraPos.w * 0.5f, 1e-4f)) {
            return false;
        }
        float invW = rcp(clip.w);
        float3 ndc = clip.xyz * invW;
        float2 uv  = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
        uvMin   = min(uvMin, uv);
        uvMax   = max(uvMax, uv);
        maxRevZ = max(maxRevZ, saturate(ndc.z));
    }

    // If AABB was completely off-screen in the previous frame, do not falsely cull it this frame.
    if (uvMax.x <= 0.0f || uvMax.y <= 0.0f || uvMin.x >= 1.0f || uvMin.y >= 1.0f) {
        return false;
    }

    uvMin = saturate(uvMin);
    uvMax = saturate(uvMax);

    float2 hizSizeF = float2(g_HiZSize);
    float2 rectPx   = (uvMax - uvMin) * hizSizeF;
    float  maxDim   = max(rectPx.x, rectPx.y);
    uint   mip      = (maxDim <= 1.0f) ? 0u : min((uint)ceil(log2(maxDim)), g_HiZMipCount - 1u);

    uint2 mipDims = max(g_HiZSize >> mip, uint2(1u, 1u));
    int2  p0      = clamp(int2(floor(uvMin * float2(mipDims))), int2(0, 0), int2(mipDims) - 1);
    int2  p1      = clamp(int2(floor(uvMax * float2(mipDims))), int2(0, 0), int2(mipDims) - 1);

    // Conservative 4-corner load of minimum (farthest in Reverse-Z) occluder depth across footprint.
    float d00 = g_PrevHiZ.Load(int3(p0.x, p0.y, (int)mip));
    float d10 = g_PrevHiZ.Load(int3(p1.x, p0.y, (int)mip));
    float d01 = g_PrevHiZ.Load(int3(p0.x, p1.y, (int)mip));
    float d11 = g_PrevHiZ.Load(int3(p1.x, p1.y, (int)mip));
    float minOccluderRevZ = min(min(d00, d10), min(d01, d11));

    // Occluded iff closest corner of subchunk AABB is strictly farther than farthest occluder.
    return (maxRevZ + g_HiZDepthBias) < minOccluderRevZ;
}

[numthreads(64, 1, 1)]
void CSCullChunks(uint3 dtid : SV_DispatchThreadID) {
    uint slot = dtid.x;
    if (slot >= g_SubchunkCount) {
        return;
    }

    SubchunkGpuDesc sc = g_Subchunks[slot];
    if ((sc.flags & 1u) == 0u || sc.quadCount == 0u) {
        return;
    }

    float yMin = clamp(sc.boundsMinY, 0.0f, 16.0f);
    float yMax = clamp(sc.boundsMaxY, yMin + 0.0625f, 16.0f);

    float3 worldMin = sc.origin + float3(0.0f, yMin, 0.0f);
    float3 worldMax = sc.origin + float3(16.0f, yMax, 16.0f);

    float3 relMin = worldMin - g_CameraPos.xyz;
    float3 relMax = worldMax - g_CameraPos.xyz;

    // Optional distance cull (conservative: nearest point on AABB to camera)
    if (g_MaxDrawDistSq > 0.0f) {
        float3 closest = clamp(float3(0.0f, 0.0f, 0.0f), relMin, relMax);
        if (dot(closest, closest) > g_MaxDrawDistSq) {
            return;
        }
    }

    // 1. Current-frame frustum cull
    if ((g_CullFlags & 2u) == 0u) {
        if (!IsAabbInsideFrustum(relMin, relMax)) {
            return;
        }
    }

    // 2. Previous-frame Hi-Z occlusion cull
    if (IsOccludedByPrevHiZ(worldMin, worldMax)) {
        return;
    }

    // Emit single ExecuteIndirect draw command with per-draw root constant subchunkSlot -> b1.
    DrawArguments args;
    args.SubchunkSlot           = slot;
    args.VertexCountPerInstance = sc.quadCount * 6u;
    args.InstanceCount          = 1u;
    args.StartVertexLocation    = 0u;
    args.StartInstanceLocation  = 0u;
    g_VisibleDraws.Append(args);
}

// ============================================================================
// CSBuildHiZ Bindings (space1) — Conservative Min Reverse-Z Mip Pyramid
// ============================================================================
cbuffer HiZBuildCB : register(b0, space1) {
    uint2 g_SrcDims;
    uint2 g_DstDims;
    uint  g_SrcMip;
    uint  g_IsCopyPass; // 1 = copy/downsample from full-res D32_FLOAT; 0 = downsample mip N-1 -> N
    uint  g_Pad0;
    uint  g_Pad1;
};

Texture2D<float>   g_HiZSrc : register(t0, space1);
RWTexture2D<float> g_HiZDst : register(u0, space1);

[numthreads(8, 8, 1)]
void CSBuildHiZ(uint3 dtid : SV_DispatchThreadID) {
    uint2 dstPx = dtid.xy;
    if (dstPx.x >= g_DstDims.x || dstPx.y >= g_DstDims.y) {
        return;
    }

    if (g_IsCopyPass != 0u && g_SrcDims.x == g_DstDims.x && g_SrcDims.y == g_DstDims.y) {
        g_HiZDst[dstPx] = g_HiZSrc.Load(int3(int2(dstPx), (int)g_SrcMip));
        return;
    }

    int2 srcMax = int2(g_SrcDims) - 1;
    int2 basePx = int2(dstPx * 2u);

    // 2x2 conservative min-reduction (Reverse-Z: min = farthest occluder)
    float d00 = g_HiZSrc.Load(int3(min(basePx + int2(0, 0), srcMax), (int)g_SrcMip));
    float d10 = g_HiZSrc.Load(int3(min(basePx + int2(1, 0), srcMax), (int)g_SrcMip));
    float d01 = g_HiZSrc.Load(int3(min(basePx + int2(0, 1), srcMax), (int)g_SrcMip));
    float d11 = g_HiZSrc.Load(int3(min(basePx + int2(1, 1), srcMax), (int)g_SrcMip));
    float minD = min(min(d00, d10), min(d01, d11));

    // Handle odd source dimensions conservatively (extra 3rd texel at right/bottom border)
    bool oddX = ((g_SrcDims.x & 1u) != 0u) && (g_SrcDims.x > 1u);
    bool oddY = ((g_SrcDims.y & 1u) != 0u) && (g_SrcDims.y > 1u);

    if (oddX) {
        float d20 = g_HiZSrc.Load(int3(min(basePx + int2(2, 0), srcMax), (int)g_SrcMip));
        float d21 = g_HiZSrc.Load(int3(min(basePx + int2(2, 1), srcMax), (int)g_SrcMip));
        minD = min(minD, min(d20, d21));
    }
    if (oddY) {
        float d02 = g_HiZSrc.Load(int3(min(basePx + int2(0, 2), srcMax), (int)g_SrcMip));
        float d12 = g_HiZSrc.Load(int3(min(basePx + int2(1, 2), srcMax), (int)g_SrcMip));
        minD = min(minD, min(d02, d12));
    }
    if (oddX && oddY) {
        float d22 = g_HiZSrc.Load(int3(min(basePx + int2(2, 2), srcMax), (int)g_SrcMip));
        minD = min(minD, d22);
    }

    g_HiZDst[dstPx] = minD;
}
