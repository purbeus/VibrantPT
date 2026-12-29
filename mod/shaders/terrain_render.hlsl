// ============================================================================
// VibrantPT Phase 5A/5C — Vertex-Pulled GPU-Driven Terrain + Actor G-Buffer Pass
// Shader Model: vs_6_5 / ps_6_5
// Entry Points:
//   - VSTerrain / PSTerrain         : Vertex-pulled persistent quad arena ->
//                                     Reverse-Z D32_FLOAT + 5 clean semantic MRTs
//   - VSActorGBuffer / PSActorGBuffer: GPU-skinned ActorGeometryCapture ->
//                                     same 5 MRTs + exact per-bone motion vectors
// ============================================================================

// Exact ContractABI.h / contract_abi.hlsli colortex1.a material bitflags
static const uint MAT_EMISSIVE_TIER_MASK      = 0x0Fu;
static const uint MAT_FLAG_FOLIAGE_CUTOUT     = 0x10u;
static const uint MAT_FLAG_WATER_TRANSMISSIVE = 0x20u;
static const uint MAT_FLAG_FIRST_PERSON_HAND  = 0x40u;
static const uint MAT_FLAG_SKY_UNLIT          = 0x80u;

// TerrainQuad::packedPosSize[26..31] flags
static const uint TQUAD_FLAG_CUTOUT    = 1u << 0;
static const uint TQUAD_FLAG_WATER     = 1u << 1;
static const uint TQUAD_FLAG_FOLIAGE   = 1u << 2;
static const uint TQUAD_FLAG_BIOME_TINT = 1u << 3;
static const uint TQUAD_FLAG_METALLIC  = 1u << 4;
static const uint TQUAD_FLAG_SUBSURFACE = 1u << 5;

struct TerrainQuad {
    uint packedPosSize;   // [0..4]=lx(0..16), [5..9]=ly(0..16), [10..14]=lz(0..16),
                          // [15..18]=spanU-1(0..15), [19..22]=spanV-1(0..15),
                          // [23..25]=faceDir(0..5: +Y,-Y,+X,-X,+Z,-Z), [26..31]=matFlags6
    uint packedBlockPbr;  // [0..15]=blockId16, [16..23]=roughness8, [24..27]=emissive4, [28..31]=metal4
    uint packedTintSss;   // [0..7]=tintR, [8..15]=tintG, [16..23]=tintB, [24..27]=sss4, [28..31]=skyLight4
    uint packedUvOrigin;  // [0..15]=u0 (UNORM16), [16..31]=v0 (UNORM16)
    uint packedUvExtent;  // [0..15]=du (UNORM16), [16..31]=dv (UNORM16)
    uint subchunkSlot;    // Index into g_Subchunks
};

struct SubchunkGpuDesc {
    float3 origin;
    uint   quadOffset;
    uint   quadCount;
    uint   flags;
    float  boundsMinY;
    float  boundsMaxY;
};

struct ActorGbufVertex {
    float3 currPosRel;    // Current frame camera-relative world position
    uint   packedAlbedo;  // R8G8B8A8_UNORM (unpolluted sRGB albedo + alpha)
    float3 prevPosRel;    // Previous frame camera-relative world position (per-bone!)
    uint   packedPbr;     // [0..7]=rough8, [8..15]=metal8, [16..23]=emissive8, [24..31]=sss8
    float3 worldNormal;   // Unit world-space normal
    uint   blockOrEntId;  // [0..15]=entity/material ID, [16..31]=flags (bit0=firstPersonHand)
};

// ============================================================================
// Shared Frame Constant Buffer (b0, space0) — 256 bytes
// ============================================================================
cbuffer TerrainFrameCB : register(b0, space0) {
    row_major float4x4 g_JitteredViewProj; // Jittered camera-relative world -> clip (Reverse-Z)
    row_major float4x4 g_UnjitteredViewProj; // Unjittered camera-relative world -> clip
    row_major float4x4 g_PrevViewProj;     // Previous unjittered camera-relative world -> clip
    float4             g_CameraPos;        // xyz = world camera pos, w = nearPlane
    float4             g_PrevCameraPos;    // xyz = prev world camera pos, w = farPlane
    uint2              g_RenderSize;       // Internal G-buffer width, height
    uint               g_HasAlbedoAtlas;   // 1 if live atlas.terrain SRV is bound at t2
    uint               g_HasMersAtlas;     // 1 if live MERS atlas SRV is bound at t3
    uint               g_HasNormalAtlas;   // 1 if live Normal atlas SRV is bound at t4
    uint               g_FrameIndex;
    float              g_NormalMapStrength;
    float              g_CutoutAlphaRef;
};

cbuffer TerrainDrawCB : register(b1, space0) {
    uint g_DrawSubchunkSlot;
};

// Terrain resources (space0)
StructuredBuffer<TerrainQuad>     g_QuadArena    : register(t0, space0);
StructuredBuffer<SubchunkGpuDesc> g_Subchunks    : register(t1, space0);
Texture2D<float4>                 g_TerrainAtlas : register(t2, space0);
Texture2D<float4>                 g_MersAtlas    : register(t3, space0);
Texture2D<float4>                 g_NormalAtlas  : register(t4, space0);

// Actor G-buffer vertex pool (space1)
StructuredBuffer<ActorGbufVertex> g_ActorVerts   : register(t0, space1);

SamplerState g_PointClamp  : register(s0, space0);
SamplerState g_LinearClamp : register(s1, space0);

// ============================================================================
// Shared Helpers
// ============================================================================
float3 SrgbToLinear(float3 c) {
    float3 safeC = max(c, 0.0f);
    float3 lo    = safeC / 12.92f;
    float3 hi    = pow((safeC + 0.055f) / 1.055f, 2.4f);
    return select((safeC <= 0.04045f), lo, hi);
}

// Octahedral unit normal encoding -> [0, 1] x [0, 1]
float2 EncodeOctNormal(float3 n) {
    float invL1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6f));
    float2 p    = n.xy * invL1;
    if (n.z < 0.0f) {
        float2 signs = float2((p.x >= 0.0f) ? 1.0f : -1.0f, (p.y >= 0.0f) ? 1.0f : -1.0f);
        p = (1.0f - abs(p.yx)) * signs;
    }
    return p * 0.5f + 0.5f;
}

uint PackOctNormal16(float3 n) {
    float2 oct = saturate(EncodeOctNormal(n));
    uint ox = (uint)round(oct.x * 255.0f) & 0xFFu;
    uint oy = (uint)round(oct.y * 255.0f) & 0xFFu;
    return ox | (oy << 8u);
}

float2 ComputeUvMotionVector(float4 currUnjClip, float4 prevClip) {
    if (abs(currUnjClip.w) <= 1e-5f || abs(prevClip.w) <= 1e-5f) {
        return float2(0.0f, 0.0f);
    }
    float2 currNdc = currUnjClip.xy * rcp(currUnjClip.w);
    float2 prevNdc = prevClip.xy * rcp(prevClip.w);
    float2 currUv  = float2(currNdc.x * 0.5f + 0.5f, 0.5f - currNdc.y * 0.5f);
    float2 prevUv  = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
    float2 mv      = prevUv - currUv;
    return (any(isnan(mv)) || any(isinf(mv))) ? float2(0.0f, 0.0f) : mv;
}

// Clean 5-MRT G-Buffer Output:
//   SV_Target0 (colortex1, R8G8B8A8_UNORM)      : Unpolluted linear albedo (zero baked AO) + matFlags
//   SV_Target1 (colortex2, R8G8B8A8_UNORM)      : Specular F0 + perceptual roughness
//   SV_Target2 (colortex3, R16G16B16A16_FLOAT)  : World normal + VibrantPT disjoint entity/sky/sss band
//   SV_Target3 (colortex4, R16G16_FLOAT)        : Exact unjittered D3D12 UV motion vector (prevUv - currUv)
//   SV_Target4 (semanticMat, R16G16B16A16_UINT) : x=blockId16, y=rough8|emissive8<<8,
//                                                 z=metal8|sss8<<8, w=octNormal16
struct GBufferOut {
    float4 colortex1   : SV_Target0;
    float4 colortex2   : SV_Target1;
    float4 colortex3   : SV_Target2;
    float2 colortex4   : SV_Target3;
    uint4  semanticMat : SV_Target4;
};

// ============================================================================
// Terrain Vertex Pulling (VSTerrain / PSTerrain)
// ============================================================================
struct VSTerrainOut {
    float4                  svPos        : SV_Position;
    float4                  currUnjClip  : TEXCOORD0;
    float4                  prevClip     : TEXCOORD1;
    float2                  tileLocalUv  : TEXCOORD2; // [0..spanU, 0..spanV] for greedy-quad tiling
    nointerpolation float4  uvRect       : TEXCOORD3; // xy = atlas u0,v0; zw = du,dv
    nointerpolation float3  worldNormal  : TEXCOORD4;
    nointerpolation float3  worldTangent : TEXCOORD5;
    nointerpolation float3  worldBitang  : TEXCOORD6;
    nointerpolation float3  tintLinear   : TEXCOORD7;
    nointerpolation uint    packedPbr    : TEXCOORD8; // blockId16 | rough8 | emissive4 | metal4
    nointerpolation uint    packedFlags  : TEXCOORD9; // [0..5]=tquadFlags, [8..11]=sss4, [12..15]=sky4
};

// 6 face directions: 0=+Y, 1=-Y, 2=+X, 3=-X, 4=+Z, 5=-Z
// All faces anchor at their exact min corner (lx, ly, lz) + faceOffset and expand strictly in
// positive +axisU (spanU) and +axisV (spanV) so greedy quads of any 1..16 size match [min, max] 1:1.
// flipWinding selects CW screen-space front-facing triangles (D3D12 FrontCounterClockwise = FALSE).
void DecodeFaceBasis(
    uint faceDir,
    out float3 normal,
    out float3 axisU,
    out float3 axisV,
    out float3 faceOffset,
    out bool   flipWinding
) {
    if (faceDir == 0u) {        // +Y (top): spanU=dX, spanV=dZ; axisU x axisV = -Y = -N -> CW
        normal      = float3(0.0f, 1.0f, 0.0f);
        axisU       = float3(1.0f, 0.0f, 0.0f);
        axisV       = float3(0.0f, 0.0f, 1.0f);
        faceOffset  = float3(0.0f, 1.0f, 0.0f);
        flipWinding = false;
    } else if (faceDir == 1u) { // -Y (bottom): spanU=dX, spanV=dZ; axisU x axisV = -Y = +N -> flip to CW
        normal      = float3(0.0f, -1.0f, 0.0f);
        axisU       = float3(1.0f, 0.0f, 0.0f);
        axisV       = float3(0.0f, 0.0f, 1.0f);
        faceOffset  = float3(0.0f, 0.0f, 0.0f);
        flipWinding = true;
    } else if (faceDir == 2u) { // +X (east): spanU=dZ, spanV=dY; axisU x axisV = -X = -N -> CW
        normal      = float3(1.0f, 0.0f, 0.0f);
        axisU       = float3(0.0f, 0.0f, 1.0f);
        axisV       = float3(0.0f, 1.0f, 0.0f);
        faceOffset  = float3(1.0f, 0.0f, 0.0f);
        flipWinding = false;
    } else if (faceDir == 3u) { // -X (west): spanU=dZ, spanV=dY; axisU x axisV = -X = +N -> flip to CW
        normal      = float3(-1.0f, 0.0f, 0.0f);
        axisU       = float3(0.0f, 0.0f, 1.0f);
        axisV       = float3(0.0f, 1.0f, 0.0f);
        faceOffset  = float3(0.0f, 0.0f, 0.0f);
        flipWinding = true;
    } else if (faceDir == 4u) { // +Z (south): spanU=dX, spanV=dY; axisU x axisV = +Z = +N -> flip to CW
        normal      = float3(0.0f, 0.0f, 1.0f);
        axisU       = float3(1.0f, 0.0f, 0.0f);
        axisV       = float3(0.0f, 1.0f, 0.0f);
        faceOffset  = float3(0.0f, 0.0f, 1.0f);
        flipWinding = true;
    } else {                    // -Z (north): spanU=dX, spanV=dY; axisU x axisV = +Z = -N -> CW
        normal      = float3(0.0f, 0.0f, -1.0f);
        axisU       = float3(1.0f, 0.0f, 0.0f);
        axisV       = float3(0.0f, 1.0f, 0.0f);
        faceOffset  = float3(0.0f, 0.0f, 0.0f);
        flipWinding = false;
    }
}

VSTerrainOut VSTerrain(uint vertexId : SV_VertexID) {
    SubchunkGpuDesc sc = g_Subchunks[g_DrawSubchunkSlot];
    uint localQuad = vertexId / 6u;
    uint cornerIdx = vertexId - localQuad * 6u;

    // Two CW screen-space front-facing triangles per quad (flipped when axisU x axisV == +normal)
    static const float2 kCornersA[6] = {
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f),
        float2(1.0f, 1.0f),
        float2(0.0f, 0.0f),
        float2(1.0f, 1.0f),
        float2(0.0f, 1.0f)
    };
    static const float2 kCornersB[6] = {
        float2(0.0f, 0.0f),
        float2(1.0f, 1.0f),
        float2(1.0f, 0.0f),
        float2(0.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(1.0f, 1.0f)
    };

    TerrainQuad q = g_QuadArena[sc.quadOffset + localQuad];

    uint lx       = q.packedPosSize & 31u;
    uint ly       = (q.packedPosSize >> 5u) & 31u;
    uint lz       = (q.packedPosSize >> 10u) & 31u;
    float spanU   = float(((q.packedPosSize >> 15u) & 15u) + 1u);
    float spanV   = float(((q.packedPosSize >> 19u) & 15u) + 1u);
    uint faceDir  = (q.packedPosSize >> 23u) & 7u;
    uint matBits6 = (q.packedPosSize >> 26u) & 63u;

    float3 faceN, axisU, axisV, faceOff;
    bool flipWinding = false;
    DecodeFaceBasis(faceDir, faceN, axisU, axisV, faceOff, flipWinding);
    float2 cUv = flipWinding ? kCornersB[cornerIdx] : kCornersA[cornerIdx];

    float3 localCorner = float3((float)lx, (float)ly, (float)lz) + faceOff
                       + axisU * (cUv.x * spanU)
                       + axisV * (cUv.y * spanV);
    float3 worldPos    = sc.origin + localCorner;

    float3 currRel = worldPos - g_CameraPos.xyz;
    float3 prevRel = worldPos - g_PrevCameraPos.xyz;

    float3 tintSrgb = float3(
        float(q.packedTintSss & 0xFFu),
        float((q.packedTintSss >> 8u) & 0xFFu),
        float((q.packedTintSss >> 16u) & 0xFFu)
    ) * (1.0f / 255.0f);

    uint sss4 = (q.packedTintSss >> 24u) & 0xFu;
    uint sky4 = (q.packedTintSss >> 28u) & 0xFu;

    float2 uv0 = float2(
        float(q.packedUvOrigin & 0xFFFFu),
        float((q.packedUvOrigin >> 16u) & 0xFFFFu)
    ) * (1.0f / 65535.0f);
    float2 uvExt = float2(
        float(q.packedUvExtent & 0xFFFFu),
        float((q.packedUvExtent >> 16u) & 0xFFFFu)
    ) * (1.0f / 65535.0f);

    VSTerrainOut o;
    o.svPos        = mul(float4(currRel, 1.0f), g_JitteredViewProj);
    o.currUnjClip  = mul(float4(currRel, 1.0f), g_UnjitteredViewProj);
    o.prevClip     = mul(float4(prevRel, 1.0f), g_PrevViewProj);
    // Keep vertical wall textures upright (v=0 at top, v=spanV at bottom)
    o.tileLocalUv  = float2(cUv.x * spanU, (faceDir >= 2u ? (1.0f - cUv.y) : cUv.y) * spanV);
    o.uvRect       = float4(uv0, uvExt);
    o.worldNormal  = faceN;
    o.worldTangent = axisU;
    o.worldBitang  = (faceDir >= 2u) ? -axisV : axisV;
    o.tintLinear   = SrgbToLinear(tintSrgb);
    o.packedPbr    = q.packedBlockPbr;
    o.packedFlags  = matBits6 | (sss4 << 8u) | (sky4 << 12u);
    return o;
}

GBufferOut PSTerrain(VSTerrainOut inp) {
    uint  blockId16   = inp.packedPbr & 0xFFFFu;
    float baseRough   = clamp(float((inp.packedPbr >> 16u) & 0xFFu) * (1.0f / 255.0f), 0.04f, 1.0f);
    float baseEmis    = float((inp.packedPbr >> 24u) & 0xFu) * (1.0f / 15.0f);
    float baseMetal   = float((inp.packedPbr >> 28u) & 0xFu) * (1.0f / 15.0f);

    uint  tquadFlags  = inp.packedFlags & 63u;
    float baseSss     = float((inp.packedFlags >> 8u) & 0xFu) * (1.0f / 15.0f);
    float skyLight    = float((inp.packedFlags >> 12u) & 0xFu) * (1.0f / 15.0f);

    bool hasTileUv = (inp.uvRect.z > 1e-6f) && (inp.uvRect.w > 1e-6f);
    float2 tileFrac = frac(inp.tileLocalUv);
    // Clamp slightly inside tile edges to prevent atlas bleeding across neighboring tiles
    float2 safeFrac = clamp(tileFrac, float2(0.002f, 0.002f), float2(0.998f, 0.998f));
    float2 atlasUv  = inp.uvRect.xy + safeFrac * inp.uvRect.zw;

    // 1. Unpolluted linear albedo (zero baked vertex AO!)
    float3 linearAlbedo = inp.tintLinear;
    float  alpha        = 1.0f;
    if (g_HasAlbedoAtlas != 0u && hasTileUv) {
        float4 texSample = g_TerrainAtlas.Sample(g_PointClamp, atlasUv);
        alpha = texSample.a;
        if ((tquadFlags & TQUAD_FLAG_CUTOUT) != 0u) {
            clip(alpha - max(g_CutoutAlphaRef, 0.1f));
        }
        float3 texLinear = SrgbToLinear(texSample.rgb);
        // Apply pure biome tint only when flagged (grass/foliage/water); never multiply baked AO!
        linearAlbedo = ((tquadFlags & TQUAD_FLAG_BIOME_TINT) != 0u)
            ? (texLinear * inp.tintLinear)
            : texLinear;
    }

    // 2. Separate MERS PBR channels (live MERS atlas when present, else quad/BlockVisualRegistry PBR)
    float metalness  = baseMetal;
    float emissive   = baseEmis;
    float roughness  = baseRough;
    float subsurface = baseSss;

    if (g_HasMersAtlas != 0u && hasTileUv) {
        float4 mers = g_MersAtlas.Sample(g_PointClamp, atlasUv);
        metalness  = mers.r;
        emissive   = max(mers.g, baseEmis);
        roughness  = clamp(mers.b, 0.04f, 1.0f);
        subsurface = max(mers.a, baseSss);
    }

    // 3. World normal (perturbed by live Normal atlas when bound, else exact geometric normal)
    float3 worldN = normalize(inp.worldNormal);
    if (g_HasNormalAtlas != 0u && hasTileUv && g_NormalMapStrength > 1e-3f) {
        float3 nSample = g_NormalAtlas.Sample(g_LinearClamp, atlasUv).xyz * 2.0f - 1.0f;
        float  nzSq    = saturate(1.0f - dot(nSample.xy, nSample.xy));
        float3 tsN     = float3(nSample.xy * g_NormalMapStrength, sqrt(max(nzSq, 1e-4f)));
        float3 perturbed = tsN.x * inp.worldTangent + tsN.y * inp.worldBitang + tsN.z * worldN;
        if (dot(perturbed, perturbed) > 1e-6f) {
            worldN = normalize(perturbed);
        }
    }

    // 4. ContractABI material bitflags
    uint matFlags = 0u;
    if (emissive > 0.02f) {
        uint tier = (uint)clamp(round(emissive * 15.0f), 1.0f, 15.0f);
        matFlags |= (tier & MAT_EMISSIVE_TIER_MASK);
    }
    if ((tquadFlags & (TQUAD_FLAG_FOLIAGE | TQUAD_FLAG_CUTOUT)) != 0u) {
        matFlags |= MAT_FLAG_FOLIAGE_CUTOUT;
    }
    if ((tquadFlags & TQUAD_FLAG_WATER) != 0u) {
        matFlags |= MAT_FLAG_WATER_TRANSMISSIVE;
    }

    // 5. Dielectric/metallic F0 + VibrantPT disjoint colortex3.a band
    float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), saturate(linearAlbedo), metalness);
    float c3Alpha = 0.0f;
    if (skyLight >= 0.94f) {
        c3Alpha += 0.08f;
    }
    if (subsurface > 0.08f && (tquadFlags & TQUAD_FLAG_FOLIAGE) == 0u) {
        c3Alpha += 0.02f;
    }

    // 6. Exact unjittered camera motion vector
    float2 mv = ComputeUvMotionVector(inp.currUnjClip, inp.prevClip);

    // 7. Clean semantic uint16x4 metadata (explicit 16-bit blockId, separate metal/sss, oct normal)
    uint rough8  = (uint)round(saturate(roughness) * 255.0f) & 0xFFu;
    uint emis8   = (uint)round(saturate(emissive) * 255.0f) & 0xFFu;
    uint metal8  = (uint)round(saturate(metalness) * 255.0f) & 0xFFu;
    uint sss8    = (uint)round(saturate(subsurface) * 255.0f) & 0xFFu;
    uint octN16  = PackOctNormal16(worldN);

    GBufferOut outG;
    outG.colortex1   = float4(saturate(linearAlbedo), float(matFlags) * (1.0f / 255.0f));
    outG.colortex2   = float4(saturate(f0), saturate(roughness));
    outG.colortex3   = float4(worldN, c3Alpha);
    outG.colortex4   = mv;
    outG.semanticMat = uint4(blockId16, rough8 | (emis8 << 8u), metal8 | (sss8 << 8u), octN16);
    return outG;
}

// ============================================================================
// GPU-Skinned Actor G-Buffer Rasterization (VSActorGBuffer / PSActorGBuffer)
// Renders ActorGeometryCapture triangles into the same 5 MRTs + Reverse-Z depth
// with exact per-bone motion vectors for DLSS-RR on Simple mode.
// ============================================================================
struct VSActorOut {
    float4               svPos        : SV_Position;
    float4               currUnjClip  : TEXCOORD0;
    float4               prevClip     : TEXCOORD1;
    float3               worldNormal  : TEXCOORD2;
    float4               albedoLinear : TEXCOORD3;
    nointerpolation uint packedPbr    : TEXCOORD4;
    nointerpolation uint blockOrEntId : TEXCOORD5;
};

VSActorOut VSActorGBuffer(uint vertexId : SV_VertexID) {
    ActorGbufVertex v = g_ActorVerts[vertexId];

    float4 srgb = float4(
        float(v.packedAlbedo & 0xFFu),
        float((v.packedAlbedo >> 8u) & 0xFFu),
        float((v.packedAlbedo >> 16u) & 0xFFu),
        float((v.packedAlbedo >> 24u) & 0xFFu)
    ) * (1.0f / 255.0f);

    VSActorOut o;
    o.svPos        = mul(float4(v.currPosRel, 1.0f), g_JitteredViewProj);
    o.currUnjClip  = mul(float4(v.currPosRel, 1.0f), g_UnjitteredViewProj);
    o.prevClip     = mul(float4(v.prevPosRel, 1.0f), g_PrevViewProj);
    o.worldNormal  = v.worldNormal;
    o.albedoLinear = float4(SrgbToLinear(srgb.rgb), srgb.a);
    o.packedPbr    = v.packedPbr;
    o.blockOrEntId = v.blockOrEntId;
    return o;
}

GBufferOut PSActorGBuffer(VSActorOut inp) {
    if (inp.albedoLinear.a < 0.1f) {
        discard;
    }

    float3 worldN = (dot(inp.worldNormal, inp.worldNormal) > 1e-6f)
        ? normalize(inp.worldNormal)
        : float3(0.0f, 1.0f, 0.0f);

    float roughness  = clamp(float(inp.packedPbr & 0xFFu) * (1.0f / 255.0f), 0.04f, 1.0f);
    float metalness  = float((inp.packedPbr >> 8u) & 0xFFu) * (1.0f / 255.0f);
    float emissive   = float((inp.packedPbr >> 16u) & 0xFFu) * (1.0f / 255.0f);
    float subsurface = float((inp.packedPbr >> 24u) & 0xFFu) * (1.0f / 255.0f);

    uint entityId16 = inp.blockOrEntId & 0xFFFFu;
    uint actorFlags = (inp.blockOrEntId >> 16u) & 0xFFFFu;

    uint matFlags = 0u;
    if (emissive > 0.02f) {
        uint tier = (uint)clamp(round(emissive * 15.0f), 1.0f, 15.0f);
        matFlags |= (tier & MAT_EMISSIVE_TIER_MASK);
    }
    if ((actorFlags & 1u) != 0u) {
        matFlags |= MAT_FLAG_FIRST_PERSON_HAND;
    }

    float3 linearAlbedo = saturate(inp.albedoLinear.rgb);
    float3 f0           = lerp(float3(0.04f, 0.04f, 0.04f), linearAlbedo, metalness);
    float2 mv           = ComputeUvMotionVector(inp.currUnjClip, inp.prevClip);

    // VibrantPT disjoint actor band: 0.75 (or 0.79 with subsurface)
    float c3Alpha = (subsurface > 0.08f) ? 0.79f : 0.75f;

    uint rough8 = (uint)round(roughness * 255.0f) & 0xFFu;
    uint emis8  = (uint)round(emissive * 255.0f) & 0xFFu;
    uint metal8 = (uint)round(metalness * 255.0f) & 0xFFu;
    uint sss8   = (uint)round(subsurface * 255.0f) & 0xFFu;
    uint octN16 = PackOctNormal16(worldN);

    GBufferOut outG;
    outG.colortex1   = float4(linearAlbedo, float(matFlags) * (1.0f / 255.0f));
    outG.colortex2   = float4(saturate(f0), roughness);
    outG.colortex3   = float4(worldN, c3Alpha);
    outG.colortex4   = mv;
    outG.semanticMat = uint4(entityId16, rough8 | (emis8 << 8u), metal8 | (sss8 << 8u), octN16);
    return outG;
}
