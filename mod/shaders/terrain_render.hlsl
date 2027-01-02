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

// TerrainQuad::packedNormFlags[24..31] flags
static const uint TQUAD_FLAG_CUTOUT     = 1u << 0;
static const uint TQUAD_FLAG_WATER      = 1u << 1;
static const uint TQUAD_FLAG_FOLIAGE    = 1u << 2;
static const uint TQUAD_FLAG_BIOME_TINT = 1u << 3;
static const uint TQUAD_FLAG_HAS_MERS   = 1u << 4;
static const uint TQUAD_FLAG_GLASS      = 1u << 5;
static const uint TQUAD_FLAG_CROSS_UV   = 1u << 6;
static const uint TQUAD_FLAG_HAS_TILE   = 1u << 7;

// TerrainQuad::packedSemantic[24..31] extra flags (matches GpuDrivenTerrain.h kTerrainQuadExtra*)
static const uint TQUAD_EXTRA_ALPHA_TINT   = 1u << 0; // Retail grass_side.tga: alpha=1 grass rim tinted, alpha=0 dirt untinted
static const uint TQUAD_EXTRA_SPARKLE      = 1u << 1; // Data-driven crystal sparkle (assigned via material_properties.json)
static const uint TQUAD_EXTRA_LANTERN_BODY = 1u << 2; // Exact Minecraft lantern.png body UV (x=0..6, y=2..9 side / 9..15 top-bot)
static const uint TQUAD_EXTRA_LANTERN_CAP  = 1u << 3; // Exact Minecraft lantern.png top cap UV (x=1..5, y=0..2)
static const uint TQUAD_EXTRA_TORCH_FLAME  = 1u << 4; // Exact Minecraft torch_on.png flame emissive gate (v <= 8/16)
static const uint TQUAD_EXTRA_GLASS_CLEAR  = 1u << 5; // Clear colorless glass (no tint, crisp specular reflection)
static const uint TQUAD_EXTRA_CHAIN_UV     = 1u << 6; // Exact Minecraft chain1/chain2.png 3x16 strip UV (u=[0..3/16], v=[0..1])
static const uint TQUAD_EXTRA_MODEL_UV     = 1u << 7; // Extended 5-bit packed model UV profile in bits [2..6]

static const uint MODEL_UV_LIGHTNING_ROD   = 1u;
static const uint MODEL_UV_END_ROD         = 2u;
static const uint MODEL_UV_END_ROD_BASE    = 3u;
static const uint MODEL_UV_CAMPFIRE_LOG    = 4u;
static const uint MODEL_UV_FLOWER_POT      = 5u;
static const uint MODEL_UV_TORCH_LIT       = 6u;
static const uint MODEL_UV_TORCH_UNLIT     = 7u;
static const uint MODEL_UV_TOPLEFT_HALF    = 8u;
static const uint MODEL_UV_CANDLE_LIT      = 9u;
static const uint MODEL_UV_CANDLE_UNLIT    = 10u;
static const uint MODEL_UV_LIVE_ATLAS      = 31u;

// 56-byte exact sub-block/Mojang-harvested quad (matches GpuDrivenTerrain.h 1:1)
struct TerrainQuad {
    uint p0xy;            // lo16=v0.x, hi16=v0.y (UNORM16 mapped to [-0.125..16.125])
    uint p0z_p1x;         // lo16=v0.z, hi16=v1.x
    uint p1yz;            // lo16=v1.y, hi16=v1.z
    uint p2xy;            // lo16=v2.x, hi16=v2.y
    uint p2z_p3x;         // lo16=v2.z, hi16=v3.x
    uint p3yz;            // lo16=v3.y, hi16=v3.z
    uint packedNormFlags; // [0..7]=nx, [8..15]=ny, [16..23]=nz (snorm8), [24..31]=tquadFlags8
    uint packedTilePbr;   // [0..15]=tileId16, [16..23]=roughness8, [24..27]=emissive4, [28..31]=metal4
    uint packedTintSss;   // [0..7]=tintB, [8..15]=tintG, [16..23]=tintR (0x00RRGGBB), [24..27]=sss4, [28..31]=skyLight4
    uint packedSemantic;  // [0..15]=blockId16, [16..23]=ipbrClass8, [24..31]=extraFlags8
    uint uv0;             // lo16=u0, hi16=v0 (UNORM16 live atlas.terrain UV)
    uint uv1;
    uint uv2;
    uint uv3;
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
    float3 currPosRel;    // Current frame camera-relative world position (12 B)
    uint   packedAlbedo;  // R8G8B8A8_UNORM vertex color (4 B)
    float3 prevPosRel;    // Previous frame camera-relative world position (12 B)
    uint   packedPbr;     // [0..7]=rough8, [8..15]=metal8, [16..23]=emissive8, [24..31]=sss8 (4 B)
    float3 worldNormal;   // Unit world-space normal (12 B)
    uint   blockOrEntId;  // [0..15]=entity/material ID, [16..31]=flags (bit0=firstPersonHand, bit1=isEntityMat) (4 B)
    float2 uv0;           // Transformed actor texture UV (8 B)
    uint   drawMeta;      // bit0=valid (4 B)
    uint   pad0;          // 4 B -> 64 bytes total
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
    uint               g_HasAlbedoAtlas;   // 1 if active-pack BlockAlbedoArray is bound at t2
    uint               g_HasMersAtlas;     // 1 if active-pack BlockMersArray is bound at t3
    uint               g_HasNormalAtlas;   // Track 1: 1 when Mojang live atlas.terrain SRV is bound at t4
    uint               g_FrameIndex;
    float              g_NormalMapStrength;
    float              g_CutoutAlphaRef;
};

cbuffer TerrainDrawCB : register(b1, space0) {
    uint g_DrawSubchunkSlot;
};

// Terrain resources (space0)
StructuredBuffer<TerrainQuad>     g_QuadArena        : register(t0, space0);
StructuredBuffer<SubchunkGpuDesc> g_Subchunks        : register(t1, space0);
Texture2D<float4>                 g_BlockAlbedoAtlas : register(t2, space0); // 64 cols x g_HasAlbedoAtlas rows (16x16 tiles)
Texture2D<float4>                 g_BlockMersAtlas   : register(t3, space0); // 64 cols x g_HasMersAtlas rows (16x16 tiles)
Texture2D<float4>                 g_LiveTerrainAtlas : register(t4, space0);

// Actor G-buffer vertex pool (space1) + per-batch actor albedo/secondary textures (space2) + live Mojang cb1
StructuredBuffer<ActorGbufVertex> g_ActorVerts        : register(t0, space1);
Texture2D<float4>                 g_ActorAlbedoTex    : register(t0, space2);
Texture2D<float4>                 g_ActorSecondaryTex : register(t1, space2);
cbuffer ActorBatchCB : register(b1, space1) {
    uint g_ActorBatchFlags;   // bit0=hasTex0, bit1=hasTex1, bit2=hasDiscard, bit3=hasCb1, bits[4..6]=matKind, bit7=isEntityMat, bit8=useDiscardVal
    uint g_ActorTexDimPacked; // lo16=width, hi16=height
    uint g_ActorPsRegsA;      // [0..7]=ov, [8..15]=colorBased, [16..23]=matCol, [24..31]=changeCol (0xFF=absent)
    uint g_ActorPsRegsB;      // [0..7]=tint, [8..15]=glint, [16..23]=fpEps/discVal, [24..31]=tintedAlpha (0xFF=absent)
};
cbuffer MojangActorFragCB : register(b2, space1) {
    float4 g_FragRegs[24]; // Exact DXIL-reflected FragmentUniforms (up to 21 regs in retail Actor/Entity PS)
};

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

float DecPos16(uint u) {
    return -0.125f + float(u & 0xFFFFu) * (16.25f / 65535.0f);
}

float2 DecUv16(uint packed) {
    return float2(float(packed & 0xFFFFu), float((packed >> 16u) & 0xFFFFu)) * (1.0f / 65535.0f);
}

float DecSnorm8(uint byteVal) {
    int s = (int)(byteVal & 0xFFu);
    if (s >= 128) s -= 256;
    return clamp(float(s) * (1.0f / 127.0f), -1.0f, 1.0f);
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
// Terrain Vertex Pulling (VSTerrain / PSTerrain) — Exact Sub-Block + Texture2DArray
// ============================================================================
struct VSTerrainOut {
    float4                  svPos        : SV_Position;
    float4                  currUnjClip  : TEXCOORD0;
    float4                  prevClip     : TEXCOORD1;
    float2                  tileUv       : TEXCOORD2; // Exact [0..1] tile UV (sub-block accurate!)
    nointerpolation float3  worldNormal  : TEXCOORD3;
    nointerpolation float3  tintLinear   : TEXCOORD4;
    nointerpolation uint    packedTilePbr: TEXCOORD5; // tileId16 | rough8 | emissive4 | metal4
    nointerpolation uint    packedFlags  : TEXCOORD6; // [0..7]=tquadFlags8, [8..11]=sss4, [12..15]=sky4, [16..23]=blockId8, [24..31]=extraFlags8
    nointerpolation float4  ipbrWorldPos : TEXCOORD7; // xyz=block world origin, w=asfloat(ipbr8)
};

bool IsTranslucentQuad(uint tquadFlags8, uint ipbr8) {
    return ((tquadFlags8 & (TQUAD_FLAG_WATER | TQUAD_FLAG_GLASS)) != 0u) || (ipbr8 == 4u);
}

// passMode: 0 = all quads (non-split fallback), 1 = opaque/cutout only, 2 = translucent only (water/glass/ice/gel/portal)
VSTerrainOut BuildTerrainVertex(uint vertexId, uint passMode) {
    SubchunkGpuDesc sc = g_Subchunks[g_DrawSubchunkSlot];
    uint localQuad = vertexId / 6u;
    uint cornerIdx = vertexId - localQuad * 6u;

    // Two CW screen-space front-facing triangles from exact packed corners (p0, p1, p2, p3)
    static const uint kTriVert[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
    uint vIdx = kTriVert[cornerIdx];

    TerrainQuad q = g_QuadArena[sc.quadOffset + localQuad];
    uint qTflags = (q.packedNormFlags >> 24u) & 0xFFu;
    uint qIpbr8  = (q.packedSemantic >> 16u) & 0xFFu;
    bool isTrans = IsTranslucentQuad(qTflags, qIpbr8);
    if ((passMode == 1u && isTrans) || (passMode == 2u && !isTrans)) {
        VSTerrainOut culled = (VSTerrainOut)0;
        return culled;
    }

    float3 p0 = float3(DecPos16(q.p0xy),        DecPos16(q.p0xy >> 16u),    DecPos16(q.p0z_p1x));
    float3 p1 = float3(DecPos16(q.p0z_p1x >> 16u), DecPos16(q.p1yz),        DecPos16(q.p1yz >> 16u));
    float3 p2 = float3(DecPos16(q.p2xy),        DecPos16(q.p2xy >> 16u),    DecPos16(q.p2z_p3x));
    float3 p3 = float3(DecPos16(q.p2z_p3x >> 16u), DecPos16(q.p3yz),        DecPos16(q.p3yz >> 16u));

    float3 localPos = (vIdx == 0u) ? p0 : ((vIdx == 1u) ? p1 : ((vIdx == 2u) ? p2 : p3));

    float3 faceN = float3(
        DecSnorm8(q.packedNormFlags),
        DecSnorm8(q.packedNormFlags >> 8u),
        DecSnorm8(q.packedNormFlags >> 16u)
    );
    float nLenSq = dot(faceN, faceN);
    faceN = (nLenSq > 1e-6f) ? (faceN * rsqrt(nLenSq)) : float3(0.0f, 1.0f, 0.0f);
    uint tquadFlags8 = (q.packedNormFlags >> 24u) & 0xFFu;
    uint extraFlags8 = (q.packedSemantic >> 24u) & 0xFFu;

    // Exact block-local & model-packed UV projection
    float3 qCenter  = 0.25f * (p0 + p1 + p2 + p3);
    float3 blkOrig  = floor(qCenter);
    float2 uv;
    if ((extraFlags8 & TQUAD_EXTRA_MODEL_UV) != 0u && (((extraFlags8 >> 2u) & 0x1Fu) == MODEL_UV_LIVE_ATLAS)) {
        uint uvPacked = (vIdx == 0u) ? q.uv0 : ((vIdx == 1u) ? q.uv1 : ((vIdx == 2u) ? q.uv2 : q.uv3));
        uv = DecUv16(uvPacked);
    } else if ((extraFlags8 & TQUAD_EXTRA_MODEL_UV) != 0u) {
        uint   modelProf = (extraFlags8 >> 2u) & 0x1Fu;
        float3 qMin      = min(min(p0, p1), min(p2, p3));
        float3 qMax      = max(max(p0, p1), max(p2, p3));
        float3 qExt      = max(qMax - qMin, float3(1e-4f, 1e-4f, 1e-4f));
        float  ax        = abs(faceN.x);
        float  ay        = abs(faceN.y);
        float  az        = abs(faceN.z);
        float2 normUv;
        if (ay >= ax && ay >= az) {
            normUv = saturate(float2((localPos.x - qMin.x) / qExt.x, (localPos.z - qMin.z) / qExt.z));
        } else if (ax >= az) {
            normUv = saturate(float2((localPos.z - qMin.z) / qExt.z, 1.0f - (localPos.y - qMin.y) / qExt.y));
        } else {
            normUv = saturate(float2((localPos.x - qMin.x) / qExt.x, 1.0f - (localPos.y - qMin.y) / qExt.y));
        }
        // Long-axis x narrow-axis coordinates for rods & crossed campfire logs (orientation-independent)
        float longC, narrowC, longSpan, narrowSpan;
        if (qExt.y >= qExt.x && qExt.y >= qExt.z) {
            longSpan = qExt.y; longC = 1.0f - saturate((localPos.y - qMin.y) / qExt.y);
            if (qExt.x >= qExt.z) { narrowSpan = qExt.x; narrowC = saturate((localPos.x - qMin.x) / qExt.x); }
            else                  { narrowSpan = qExt.z; narrowC = saturate((localPos.z - qMin.z) / qExt.z); }
        } else if (qExt.x >= qExt.z) {
            longSpan = qExt.x; longC = saturate((localPos.x - qMin.x) / qExt.x);
            if (qExt.y >= qExt.z) { narrowSpan = qExt.y; narrowC = 1.0f - saturate((localPos.y - qMin.y) / qExt.y); }
            else                  { narrowSpan = qExt.z; narrowC = saturate((localPos.z - qMin.z) / qExt.z); }
        } else {
            longSpan = qExt.z; longC = saturate((localPos.z - qMin.z) / qExt.z);
            if (qExt.y >= qExt.x) { narrowSpan = qExt.y; narrowC = 1.0f - saturate((localPos.y - qMin.y) / qExt.y); }
            else                  { narrowSpan = qExt.x; narrowC = saturate((localPos.x - qMin.x) / qExt.x); }
        }
        if (modelProf == MODEL_UV_LIGHTNING_ROD) {
            // lightning_rod.png: 4x4 bulb at (0..3,0..3), 2x12 shaft at (0..1,4..15)
            if (longSpan > 0.35f) {
                uv = float2(narrowC * (2.0f / 16.0f), (4.0f / 16.0f) + longC * (12.0f / 16.0f));
            } else {
                uv = normUv * (4.0f / 16.0f);
            }
        } else if (modelProf == MODEL_UV_END_ROD) {
            // end_rod.png: 2x15 glowing white rod at (0..1,0..14)
            uv = float2(narrowC * (2.0f / 16.0f), longC * (15.0f / 16.0f));
        } else if (modelProf == MODEL_UV_END_ROD_BASE) {
            // end_rod.png: 4x4 purpur base at (2..5,2..5)
            uv = float2(2.0f / 16.0f, 2.0f / 16.0f) + normUv * (4.0f / 16.0f);
        } else if (modelProf == MODEL_UV_CAMPFIRE_LOG) {
            // campfire_log.png: 16x4 bark (0..15,0..3), 4x4 log end (0..3,4..7), 16x8 ash/embers (0..15,8..15)
            if (longSpan > 0.60f) {
                uv = float2(longC, narrowC * (4.0f / 16.0f));
            } else if (qExt.y <= 0.10f && max(qExt.x, qExt.z) > 0.30f) {
                uv = float2(normUv.x, (8.0f / 16.0f) + normUv.y * (8.0f / 16.0f));
            } else {
                uv = float2(normUv.x * (4.0f / 16.0f), (4.0f / 16.0f) + normUv.y * (4.0f / 16.0f));
            }
        } else if (modelProf == MODEL_UV_FLOWER_POT) {
            // flower_pot.png: rim (5..10,5..10) on top, solid terracotta wall (5..10,10..15) on sides/bottom
            if (ay >= ax && ay >= az && faceN.y > 0.0f) {
                uv = float2(5.0f / 16.0f, 5.0f / 16.0f) + normUv * (6.0f / 16.0f);
            } else {
                uv = float2(5.0f / 16.0f, 10.0f / 16.0f) + normUv * (6.0f / 16.0f);
            }
        } else if (modelProf == MODEL_UV_TORCH_LIT || modelProf == MODEL_UV_TORCH_UNLIT) {
            // torch_on/soul/copper/redstone/lever: 2x10 stick at (7..8,6..15); top cap (+Y) at (7..8,6..7), bottom (-Y) wooden base at (7..8,14..15)
            if (ay >= ax && ay >= az) {
                uv = (faceN.y > 0.0f)
                    ? (float2(7.0f / 16.0f, 6.0f / 16.0f) + normUv * (2.0f / 16.0f))
                    : (float2(7.0f / 16.0f, 14.0f / 16.0f) + normUv * (2.0f / 16.0f));
            } else {
                uv = float2((7.0f / 16.0f) + normUv.x * (2.0f / 16.0f), (6.0f / 16.0f) + normUv.y * (10.0f / 16.0f));
            }
        } else if (modelProf == MODEL_UV_TOPLEFT_HALF) {
            // bell_side/top/bottom: top-left 8x8 quadrant (0..7,0..7)
            uv = normUv * 0.5f;
        } else {
            // MODEL_UV_CANDLE_LIT / UNLIT: 2x6 candle body
            if (ay >= ax && ay >= az) {
                uv = float2(normUv.x * (2.0f / 16.0f), (6.0f / 16.0f) + normUv.y * (2.0f / 16.0f));
            } else {
                uv = float2(normUv.x * (2.0f / 16.0f), (8.0f / 16.0f) + normUv.y * (6.0f / 16.0f));
            }
        }
    } else if ((extraFlags8 & TQUAD_EXTRA_CHAIN_UV) != 0u) {
        // Exact Minecraft chain1.png / chain2.png 3x16 strip UV (pixels x=0..2, y=0..15) along quad narrow x long axis!
        float3 qMin = min(min(p0, p1), min(p2, p3));
        float3 qMax = max(max(p0, p1), max(p2, p3));
        float3 qExt = max(qMax - qMin, float3(1e-4f, 1e-4f, 1e-4f));
        float  vCoord, uCoord;
        if (qExt.y >= qExt.x && qExt.y >= qExt.z) {
            vCoord = 1.0f - saturate((localPos.y - qMin.y) / qExt.y);
            uCoord = (qExt.x >= qExt.z) ? saturate((localPos.x - qMin.x) / qExt.x) : saturate((localPos.z - qMin.z) / qExt.z);
        } else if (qExt.x >= qExt.z) {
            vCoord = saturate((localPos.x - qMin.x) / qExt.x);
            uCoord = (qExt.y >= qExt.z) ? saturate((localPos.y - qMin.y) / qExt.y) : saturate((localPos.z - qMin.z) / qExt.z);
        } else {
            vCoord = saturate((localPos.z - qMin.z) / qExt.z);
            uCoord = (qExt.y >= qExt.x) ? saturate((localPos.y - qMin.y) / qExt.y) : saturate((localPos.x - qMin.x) / qExt.x);
        }
        uv = float2(uCoord * (3.0f / 16.0f), vCoord);
    } else if ((tquadFlags8 & TQUAD_FLAG_CROSS_UV) != 0u) {
        // Horizontal span along XZ diagonal + upright vertical V
        float2 minXZ = min(min(p0.xz, p1.xz), min(p2.xz, p3.xz));
        float2 maxXZ = max(max(p0.xz, p1.xz), max(p2.xz, p3.xz));
        float  uSpan = max(maxXZ.x - minXZ.x, 1e-4f);
        float  uCoord = saturate((localPos.x - minXZ.x) / uSpan);
        float  minY = min(min(p0.y, p1.y), min(p2.y, p3.y));
        float  maxY = max(max(p0.y, p1.y), max(p2.y, p3.y));
        float  vCoord = 1.0f - saturate((localPos.y - minY) / max(maxY - minY, 1e-4f));
        uv = float2(uCoord, vCoord);
    } else if ((extraFlags8 & (TQUAD_EXTRA_LANTERN_BODY | TQUAD_EXTRA_LANTERN_CAP)) != 0u) {
        // Exact Minecraft Bedrock lantern.png UV layout (verified 1:1 on retail 16x16 frame 0):
        //   Body side: x=[0..6]/16, y=[2..9]/16 | Body top/bot: x=[0..6]/16, y=[9..15]/16
        //   Top cap:   x=[1..5]/16, y=[0..2]/16
        float3 qMin = min(min(p0, p1), min(p2, p3));
        float3 qMax = max(max(p0, p1), max(p2, p3));
        float3 qExt = max(qMax - qMin, float3(1e-4f, 1e-4f, 1e-4f));
        float  ax   = abs(faceN.x);
        float  ay   = abs(faceN.y);
        float  az   = abs(faceN.z);
        float2 normUv;
        if (ay >= ax && ay >= az) {
            normUv = saturate(float2((localPos.x - qMin.x) / qExt.x, (localPos.z - qMin.z) / qExt.z));
        } else if (ax >= az) {
            normUv = saturate(float2((localPos.z - qMin.z) / qExt.z, 1.0f - (localPos.y - qMin.y) / qExt.y));
        } else {
            normUv = saturate(float2((localPos.x - qMin.x) / qExt.x, 1.0f - (localPos.y - qMin.y) / qExt.y));
        }
        if ((extraFlags8 & TQUAD_EXTRA_LANTERN_CAP) != 0u) {
            uv = float2(1.0f / 16.0f, 0.0f) + normUv * float2(4.0f / 16.0f, 2.0f / 16.0f);
        } else if (ay >= ax && ay >= az) {
            uv = float2(0.0f, 9.0f / 16.0f) + normUv * float2(6.0f / 16.0f, 6.0f / 16.0f);
        } else {
            uv = float2(0.0f, 2.0f / 16.0f) + normUv * float2(6.0f / 16.0f, 7.0f / 16.0f);
        }
    } else {
        float3 loc = localPos - blkOrig;
        float  ax  = abs(faceN.x);
        float  ay  = abs(faceN.y);
        float  az  = abs(faceN.z);
        if (ay >= ax && ay >= az) {
            uv = float2(loc.x, loc.z);
        } else if (ax >= az) {
            uv = float2(loc.z, 1.0f - loc.y);
        } else {
            uv = float2(loc.x, 1.0f - loc.y);
        }
    }

    float3 worldPos = sc.origin + localPos;
    float3 currRel  = worldPos - g_CameraPos.xyz;
    float3 prevRel  = worldPos - g_PrevCameraPos.xyz;

    // 0x00RRGGBB unpacking (R at [16..23], G at [8..15], B at [0..7]) — exact match to BlockVisualRegistry & kMat64Rgb!
    float3 tintSrgb = float3(
        float((q.packedTintSss >> 16u) & 0xFFu),
        float((q.packedTintSss >> 8u)  & 0xFFu),
        float( q.packedTintSss         & 0xFFu)
    ) * (1.0f / 255.0f);

    uint sss4        = (q.packedTintSss >> 24u) & 0xFu;
    uint sky4        = (q.packedTintSss >> 28u) & 0xFu;
    uint idOrIpbr8   = (passMode == 2u) ? qIpbr8 : (q.packedSemantic & 0xFFu);

    VSTerrainOut o;
    o.svPos         = mul(float4(currRel, 1.0f), (passMode == 2u) ? g_UnjitteredViewProj : g_JitteredViewProj);
    o.currUnjClip   = mul(float4(currRel, 1.0f), g_UnjitteredViewProj);
    o.prevClip      = mul(float4(prevRel, 1.0f), g_PrevViewProj);
    o.tileUv        = uv;
    o.worldNormal   = faceN;
    o.tintLinear    = SrgbToLinear(tintSrgb);
    o.packedTilePbr = q.packedTilePbr;
    o.packedFlags   = tquadFlags8 | (sss4 << 8u) | (sky4 << 12u) | (idOrIpbr8 << 16u) | (extraFlags8 << 24u);
    o.ipbrWorldPos  = float4(sc.origin + blkOrig, asfloat(qIpbr8));
    return o;
}

VSTerrainOut VSTerrain(uint vertexId : SV_VertexID) {
    return BuildTerrainVertex(vertexId, 0u);
}

VSTerrainOut VSTerrainOpaque(uint vertexId : SV_VertexID) {
    return BuildTerrainVertex(vertexId, 1u);
}

VSTerrainOut VSTerrainTrans(uint vertexId : SV_VertexID) {
    return BuildTerrainVertex(vertexId, 2u);
}

GBufferOut PSTerrain(VSTerrainOut inp) {
    uint  tileId16    = inp.packedTilePbr & 0xFFFFu;
    float baseRough   = clamp(float((inp.packedTilePbr >> 16u) & 0xFFu) * (1.0f / 255.0f), 0.04f, 1.0f);
    float baseEmis    = float((inp.packedTilePbr >> 24u) & 0xFu) * (1.0f / 15.0f);
    float baseMetal   = float((inp.packedTilePbr >> 28u) & 0xFu) * (1.0f / 15.0f);

    uint  tquadFlags  = inp.packedFlags & 0xFFu;
    float baseSss     = float((inp.packedFlags >> 8u) & 0xFu) * (1.0f / 15.0f);
    float skyLight    = float((inp.packedFlags >> 12u) & 0xFu) * (1.0f / 15.0f);
    uint  blockId16   = (inp.packedFlags >> 16u) & 0xFFu;
    uint  extraFlags  = (inp.packedFlags >> 24u) & 0xFFu;
    uint  ipbr8       = asuint(inp.ipbrWorldPos.w) & 0xFFu;

    bool   isLiveAtlas = ((extraFlags & TQUAD_EXTRA_MODEL_UV) != 0u) && (((extraFlags >> 2u) & 0x1Fu) == MODEL_UV_LIVE_ATLAS);
    float2 safeUv      = clamp(inp.tileUv, float2(0.0002f, 0.0002f), float2(0.9998f, 0.9998f));
    bool   hasTile     = !isLiveAtlas && (g_HasAlbedoAtlas > 0u) && ((tquadFlags & TQUAD_FLAG_HAS_TILE) != 0u) && (tileId16 > 0u);
    float2 atlasUv     = float2(0.0f, 0.0f);
    if (hasTile) {
        uint tileX = tileId16 & 63u;
        uint tileY = tileId16 >> 6u;
        atlasUv = (float2(float(tileX), float(tileY)) + clamp(inp.tileUv, 0.001f, 0.999f)) * float2(1.0f / 64.0f, rcp(float(g_HasAlbedoAtlas)));
    }

    // 1. Unpolluted linear albedo from Mojang live atlas.terrain (Track 1) or legacy 64-col pack atlas
    float3 linearAlbedo = inp.tintLinear;
    float3 rawTexRgb    = float3(0.0f, 0.0f, 0.0f);
    float  texAlpha     = 1.0f;
    if (isLiveAtlas && g_HasNormalAtlas > 0u) {
        float4 texSample = g_LiveTerrainAtlas.SampleLevel(g_PointClamp, safeUv, 0.0f);
        rawTexRgb = texSample.rgb;
        texAlpha  = texSample.a;
        if ((tquadFlags & TQUAD_FLAG_CUTOUT) != 0u) {
            clip(texSample.a - max(g_CutoutAlphaRef, 0.45f));
        }
        float3 texLinear = SrgbToLinear(texSample.rgb);
        if ((tquadFlags & TQUAD_FLAG_GLASS) == 0u && (extraFlags & TQUAD_EXTRA_ALPHA_TINT) != 0u) {
            linearAlbedo = texLinear * lerp(float3(1.0f, 1.0f, 1.0f), inp.tintLinear, texSample.a);
        } else if ((tquadFlags & TQUAD_FLAG_BIOME_TINT) != 0u) {
            linearAlbedo = texLinear * inp.tintLinear;
        } else {
            linearAlbedo = texLinear;
        }
    } else if (hasTile) {
        float4 texSample = g_BlockAlbedoAtlas.Sample(g_PointClamp, atlasUv);
        rawTexRgb = texSample.rgb;
        texAlpha  = texSample.a;
        if ((tquadFlags & TQUAD_FLAG_CUTOUT) != 0u) {
            clip(texSample.a - max(g_CutoutAlphaRef, 0.45f));
        }
        float3 texLinear = SrgbToLinear(texSample.rgb);
        if ((tquadFlags & TQUAD_FLAG_GLASS) == 0u && (extraFlags & TQUAD_EXTRA_ALPHA_TINT) != 0u) {
            linearAlbedo = texLinear * lerp(float3(1.0f, 1.0f, 1.0f), inp.tintLinear, texSample.a);
        } else if ((tquadFlags & TQUAD_FLAG_BIOME_TINT) != 0u) {
            linearAlbedo = texLinear * inp.tintLinear;
        } else {
            linearAlbedo = texLinear;
        }
    }

    // 2. Per-texel PBR MERS from active pack (vanilla 1,322+ _mer/_mers maps + user packs) or iPBR fallback
    float metalness  = baseMetal;
    float emissive   = baseEmis;
    float roughness  = baseRough;
    float subsurface = baseSss;

    bool sampleMers = (g_HasMersAtlas > 0u) && ((tquadFlags & TQUAD_FLAG_HAS_MERS) != 0u) && (tileId16 > 0u) && (hasTile || isLiveAtlas);
    if (sampleMers) {
        float2 mersUv = atlasUv;
        if (isLiveAtlas) {
            // Unpack live atlas dimensions from g_HasNormalAtlas (lo16=width, hi16=height) — zero per-pixel GetDimensions()!
            uint liveW = max(g_HasNormalAtlas & 0xFFFFu, 16u);
            uint liveH = max((g_HasNormalAtlas >> 16u) & 0xFFFFu, 16u);
            float2 tileLocalUv = frac(safeUv * float2(float(liveW) * (1.0f / 16.0f), float(liveH) * (1.0f / 16.0f)));
            uint mTileX = tileId16 & 63u;
            uint mTileY = tileId16 >> 6u;
            mersUv = (float2(float(mTileX), float(mTileY)) + clamp(tileLocalUv, 0.001f, 0.999f)) * float2(1.0f / 64.0f, rcp(float(g_HasMersAtlas)));
        }
        float4 mers = g_BlockMersAtlas.Sample(g_PointClamp, mersUv);
        metalness  = mers.r;
        emissive   = max(mers.g, baseEmis);
        roughness  = clamp(mers.b, 0.04f, 1.0f);
        subsurface = max(mers.a, baseSss);
    }

    // 2b. Per-block partial emissive parity with gbuffer_rd_unpack.hlsl:
    //   - Brewing stand (ipbr 26): warm glow strictly on yellow/orange blaze-rod texels (stone/arms stay matte).
    //   - Firefly bush (ipbr 13 + foliage): live flipbook bright-yellow firefly dots with slow per-block sine pulse.
    if (ipbr8 == 26u) {
        float sPeak  = max(rawTexRgb.r, max(rawTexRgb.g, rawTexRgb.b));
        float sMin   = min(rawTexRgb.r, min(rawTexRgb.g, rawTexRgb.b));
        float sChrom = sPeak - sMin;
        if (sChrom > 0.08f && max(rawTexRgb.r, rawTexRgb.g) > rawTexRgb.b + 0.08f && max(rawTexRgb.r, rawTexRgb.g) > 0.22f) {
            emissive = max(emissive, 11.0f / 15.0f);
        } else {
            emissive = 0.0f;
        }
    } else if (ipbr8 == 13u && ((tquadFlags & TQUAD_FLAG_FOLIAGE) != 0u)) {
        // Exact retail firefly_bush_firefly.png flipbook blip discriminator:
        //   - firefly_bush.png leaf tips max at (161,125,55) -> (0.631, 0.490, 0.216), b <= 0.255 -> 100% rejected
        //   - firefly_bush_firefly.png animated blips are pale creamy yellow (135..255, 131..255, 90..225) -> 100% matched
        bool isFireflyDot = (rawTexRgb.r > 0.52f && rawTexRgb.g > 0.50f && rawTexRgb.b > 0.33f &&
                             abs(rawTexRgb.r - rawTexRgb.g) < 0.08f && rawTexRgb.r >= rawTexRgb.b);
        if (isFireflyDot) {
            float pulse = 0.55f + 0.45f * (0.5f + 0.5f * sin(float(g_FrameIndex) * 0.035f + dot(floor(inp.ipbrWorldPos.xyz), float3(1.7f, 2.3f, 3.1f))));
            emissive = 0.90f * pulse;
        } else {
            emissive = 0.0f;
        }
    } else if (ipbr8 == 11u && !sampleMers) {
        // Enchanting table / sculk without per-texel MERS: never blanket-emit obsidian or red cloth
        emissive = 0.0f;
    }

    // Exact model-UV emissive gating — MUST NOT run on isLiveAtlas (MODEL_UV_LIVE_ATLAS=31 shares bits 2..6 with legacy flags!)
    if (!isLiveAtlas) {
        if ((extraFlags & TQUAD_EXTRA_MODEL_UV) != 0u) {
            uint modelProf = (extraFlags >> 2u) & 0x1Fu;
            if (modelProf == MODEL_UV_LIGHTNING_ROD) {
                emissive = (baseEmis > 0.01f) ? max(emissive, baseEmis) : 0.0f;
            } else if (modelProf == MODEL_UV_END_ROD_BASE || modelProf == MODEL_UV_TORCH_UNLIT ||
                       modelProf == MODEL_UV_CANDLE_UNLIT || modelProf == MODEL_UV_FLOWER_POT ||
                       modelProf == MODEL_UV_TOPLEFT_HALF) {
                emissive = 0.0f;
            } else if (modelProf == MODEL_UV_TORCH_LIT) {
                bool inFlame = (inp.worldNormal.y > 0.5f) || (safeUv.y <= (8.2f / 16.0f));
                emissive = (inFlame && baseEmis > 0.01f) ? max(emissive, 0.95f) : 0.0f;
            } else if (modelProf == MODEL_UV_CANDLE_LIT) {
                bool inWick = (inp.worldNormal.y > 0.5f) || (safeUv.y <= (8.5f / 16.0f));
                emissive = (inWick && baseEmis > 0.01f) ? max(emissive, 0.90f) : 0.0f;
            } else if (modelProf == MODEL_UV_CAMPFIRE_LOG) {
                if (baseEmis <= 0.01f) {
                    emissive = 0.0f;
                }
            }
        } else if ((extraFlags & TQUAD_EXTRA_LANTERN_BODY) != 0u) {
            bool inGlassCore = (abs(inp.worldNormal.y) < 0.5f) &&
                               (safeUv.x >= (1.0f / 16.0f)) && (safeUv.x <= (5.0f / 16.0f)) &&
                               (safeUv.y >= (3.0f / 16.0f)) && (safeUv.y <= (8.0f / 16.0f));
            if (inGlassCore && baseEmis > 0.01f) {
                emissive  = max(emissive, 0.95f);
                roughness = max(roughness, 0.35f);
            } else {
                emissive  = 0.0f;
                metalness = max(metalness, 0.78f);
                roughness = clamp(roughness, 0.25f, 0.50f);
            }
        } else if ((extraFlags & TQUAD_EXTRA_LANTERN_CAP) != 0u) {
            emissive = 0.0f;
        } else if ((extraFlags & TQUAD_EXTRA_TORCH_FLAME) != 0u) {
            bool inFlame = (inp.worldNormal.y > 0.5f) || (safeUv.y <= (8.2f / 16.0f));
            emissive = (inFlame && baseEmis > 0.01f) ? max(emissive, 0.95f) : 0.0f;
        }
    }

    // 3. Exact geometric world normal (NaN/degenerate guarded)
    float  wnLenSq = dot(inp.worldNormal, inp.worldNormal);
    float3 worldN  = (wnLenSq > 1e-6f && !any(isnan(inp.worldNormal)) && !any(isinf(inp.worldNormal)))
        ? (inp.worldNormal * rsqrt(wnLenSq))
        : float3(0.0f, 1.0f, 0.0f);
    if (any(isnan(linearAlbedo)) || any(isinf(linearAlbedo))) {
        linearAlbedo = float3(0.5f, 0.5f, 0.5f);
    }

    // 4. ContractABI material bitflags + exact composite.hlsl colortex3.a semantics:
    //    - Water:   MAT_FLAG_WATER_TRANSMISSIVE + c3.a == 0.0          -> composite.hlsl isWater = true
    //    - Glass:   MAT_FLAG_WATER_TRANSMISSIVE + c3.a in (0.04..0.45] -> composite.hlsl isGlass = true (alpha-driven opacity!)
    //    - Sparkle: c3.a += 0.02 strictly when MaterialPropertyTable sets TQUAD_EXTRA_SPARKLE
    bool isWater = (tquadFlags & TQUAD_FLAG_WATER) != 0u;
    bool isGlass = (tquadFlags & TQUAD_FLAG_GLASS) != 0u;

    uint matFlags = 0u;
    if (emissive > 0.017f && !isWater && !isGlass) {
        uint tier = (uint)clamp(round(emissive * 15.0f), 1.0f, 15.0f);
        matFlags |= (tier & MAT_EMISSIVE_TIER_MASK);
    }
    if ((tquadFlags & (TQUAD_FLAG_FOLIAGE | TQUAD_FLAG_CUTOUT)) != 0u && !isWater && !isGlass) {
        matFlags |= MAT_FLAG_FOLIAGE_CUTOUT;
    }
    if (isWater || isGlass) {
        matFlags |= MAT_FLAG_WATER_TRANSMISSIVE;
    }

    // 5. Dielectric/metallic F0 + VibrantPT disjoint colortex3.a band
    float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), saturate(linearAlbedo), metalness);
    float c3Alpha = 0.0f;
    if (isWater) {
        c3Alpha = 0.0f;
    } else if (isGlass) {
        bool isClearGlass = isLiveAtlas
            ? ((extraFlags & TQUAD_EXTRA_ALPHA_TINT) != 0u)
            : ((extraFlags & TQUAD_EXTRA_MODEL_UV) == 0u && (extraFlags & TQUAD_EXTRA_GLASS_CLEAR) != 0u);
        if (isClearGlass) {
            // Clear glass: transparent center (0.06, pure refraction+reflection) vs crisp white streak/border frame (0.36)
            c3Alpha = (texAlpha > 0.35f) ? 0.36f : 0.06f;
            if (texAlpha <= 0.35f) linearAlbedo = float3(0.95f, 0.97f, 1.0f);
        } else {
            // Stained glass: translucent tinted body (0.12..0.22) vs opaque 1-texel border frame (0.36)
            c3Alpha = (texAlpha >= 0.72f) ? 0.36f : lerp(0.12f, 0.22f, saturate(texAlpha / 0.72f));
        }
    } else {
        bool isThinSheetSss = ((tquadFlags & (TQUAD_FLAG_FOLIAGE | TQUAD_FLAG_CUTOUT)) == 0u) && (baseSss >= 0.75f);
        if (isThinSheetSss) {
            // Thin transmissive block band (carpets, moss carpets, 1-layer snow):
            // 0.20 (indoor) / 0.32 (outdoor skyLight>=0.94) — disjoint from sparkle (0.02/0.10) & preserves hasFullSkyLight!
            c3Alpha = (skyLight >= 0.94f) ? 0.32f : 0.20f;
        } else {
            if (skyLight >= 0.94f) {
                c3Alpha += 0.08f;
            }
            if ((extraFlags & TQUAD_EXTRA_SPARKLE) != 0u) {
                c3Alpha += 0.02f;
            }
        }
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
// Simple-Mode Dedicated Translucent G-Buffer Pass (PSTerrainTranslucent)
// Writes exact CSTranslucent c6 (linear albedo + opacity) & c7 (normal + classId)
// over Reverse-Z mTransDepthD32f (pre-seeded from opaque mDepthD32f).
// ============================================================================
struct TransGBufferOut {
    float4 colortex6 : SV_Target0;
    float4 colortex7 : SV_Target1;
};

TransGBufferOut PSTerrainTranslucent(VSTerrainOut inp) {
    uint tileId16   = inp.packedTilePbr & 0xFFFFu;
    uint tquadFlags = inp.packedFlags & 0xFFu;
    uint ipbr8      = (inp.packedFlags >> 16u) & 0xFFu;
    uint extraFlags = (inp.packedFlags >> 24u) & 0xFFu;

    bool   isLiveAtlas = ((extraFlags & TQUAD_EXTRA_MODEL_UV) != 0u) && (((extraFlags >> 2u) & 0x1Fu) == MODEL_UV_LIVE_ATLAS);
    float2 safeUv      = clamp(inp.tileUv, float2(0.0002f, 0.0002f), float2(0.9998f, 0.9998f));
    bool   hasTile     = !isLiveAtlas && (g_HasAlbedoAtlas > 0u) && ((tquadFlags & TQUAD_FLAG_HAS_TILE) != 0u) && (tileId16 > 0u);

    float3 linearAlbedo = inp.tintLinear;
    float  texAlpha     = 1.0f;
    if (isLiveAtlas && g_HasNormalAtlas > 0u) {
        float4 texSample = g_LiveTerrainAtlas.SampleLevel(g_PointClamp, safeUv, 0.0f);
        texAlpha = texSample.a;
        float3 texLinear = SrgbToLinear(texSample.rgb);
        linearAlbedo = ((tquadFlags & TQUAD_FLAG_BIOME_TINT) != 0u) ? (texLinear * inp.tintLinear) : texLinear;
    } else if (hasTile) {
        uint tileX = tileId16 & 63u;
        uint tileY = tileId16 >> 6u;
        float2 atlasUv = (float2(float(tileX), float(tileY)) + clamp(inp.tileUv, 0.001f, 0.999f)) * float2(1.0f / 64.0f, rcp(float(g_HasAlbedoAtlas)));
        float4 texSample = g_BlockAlbedoAtlas.Sample(g_PointClamp, atlasUv);
        texAlpha = texSample.a;
        float3 texLinear = SrgbToLinear(texSample.rgb);
        linearAlbedo = ((tquadFlags & TQUAD_FLAG_BIOME_TINT) != 0u) ? (texLinear * inp.tintLinear) : texLinear;
    }

    float  tnLenSq = dot(inp.worldNormal, inp.worldNormal);
    float3 worldN  = (tnLenSq > 1e-6f && !any(isnan(inp.worldNormal)) && !any(isinf(inp.worldNormal)))
        ? (inp.worldNormal * rsqrt(tnLenSq))
        : float3(0.0f, 1.0f, 0.0f);
    if (any(isnan(linearAlbedo)) || any(isinf(linearAlbedo))) {
        linearAlbedo = float3(0.5f, 0.5f, 0.5f);
    }
    bool isWater  = (tquadFlags & TQUAD_FLAG_WATER) != 0u;
    bool isPortal = (ipbr8 == 4u);
    bool isGel    = (ipbr8 == 53u);
    bool isTinted = (ipbr8 == 52u);
    bool isClear  = !isWater && !isPortal && !isGel && !isTinted &&
                    (isLiveAtlas ? ((extraFlags & TQUAD_EXTRA_ALPHA_TINT) != 0u)
                                 : ((extraFlags & TQUAD_EXTRA_MODEL_UV) == 0u && (extraFlags & TQUAD_EXTRA_GLASS_CLEAR) != 0u));

    float classId = 0.75f;
    float alpha   = 0.45f;
    if (isWater) {
        classId = 0.25f;
        alpha   = 0.25f;
    } else if (isPortal) {
        classId = 1.00f;
        alpha   = 0.68f;
    } else if (isGel) {
        classId = 0.52f;
        alpha   = 0.76f;
    } else if (isTinted) {
        classId = 0.68f;
        alpha   = 0.72f;
    } else if (isClear) {
        classId = 0.75f;
        if (texAlpha <= 0.35f) {
            alpha = 0.06f;
            linearAlbedo = float3(0.95f, 0.97f, 1.0f);
        } else {
            alpha = 0.86f;
        }
    } else {
        classId = 0.75f;
        alpha   = (texAlpha >= 0.72f) ? 0.88f : lerp(0.32f, 0.58f, saturate(texAlpha / 0.72f));
    }

    TransGBufferOut outT;
    outT.colortex6 = float4(saturate(linearAlbedo), saturate(alpha));
    outT.colortex7 = float4(worldN * 0.5f + 0.5f, classId);
    return outT;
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
    float3               vtxColorSrgb : TEXCOORD3;
    float2               uv0          : TEXCOORD4;
    nointerpolation uint packedPbr    : TEXCOORD5;
    nointerpolation uint blockOrEntId : TEXCOORD6;
    float3               currRelPos   : TEXCOORD7;
};

VSActorOut VSActorGBuffer(uint vertexId : SV_VertexID) {
    ActorGbufVertex v = g_ActorVerts[vertexId];

    if ((v.drawMeta & 1u) == 0u) {
        VSActorOut culled = (VSActorOut)0;
        return culled;
    }

    float3 srgbRgb = float3(
        float(v.packedAlbedo & 0xFFu),
        float((v.packedAlbedo >> 8u) & 0xFFu),
        float((v.packedAlbedo >> 16u) & 0xFFu)
    ) * (1.0f / 255.0f);

    VSActorOut o;
    o.svPos        = mul(float4(v.currPosRel, 1.0f), g_JitteredViewProj);
    o.currUnjClip  = mul(float4(v.currPosRel, 1.0f), g_UnjitteredViewProj);
    o.prevClip     = mul(float4(v.prevPosRel, 1.0f), g_PrevViewProj);
    o.worldNormal  = v.worldNormal;
    o.vtxColorSrgb = srgbRgb;
    o.uv0          = v.uv0;
    o.packedPbr    = v.packedPbr;
    o.blockOrEntId = v.blockOrEntId;
    o.currRelPos   = v.currPosRel;
    return o;
}

GBufferOut PSActorGBuffer(VSActorOut inp) {
    bool hasTex0       = (g_ActorBatchFlags & 1u) != 0u;
    bool hasTex1       = (g_ActorBatchFlags & 2u) != 0u;
    bool hasDiscard    = (g_ActorBatchFlags & 4u) != 0u;
    bool hasCb1        = (g_ActorBatchFlags & 8u) != 0u;
    uint matKind       = (g_ActorBatchFlags >> 4u) & 7u; // 0=Actor/ActorBase, 1=Entity, 2=ActorTint, 3=ActorGlint
    bool isEntityFlag  = (g_ActorBatchFlags & 128u) != 0u;
    bool useDiscardVal = (g_ActorBatchFlags & 256u) != 0u;

    uint texW = g_ActorTexDimPacked & 0xFFFFu;
    uint texH = (g_ActorTexDimPacked >> 16u) & 0xFFFFu;

    uint ovReg          =  g_ActorPsRegsA        & 0xFFu;
    uint cbReg          = (g_ActorPsRegsA >>  8u) & 0xFFu;
    uint matColReg      = (g_ActorPsRegsA >> 16u) & 0xFFu;
    uint changeReg      = (g_ActorPsRegsA >> 24u) & 0xFFu;
    uint tintReg        =  g_ActorPsRegsB        & 0xFFu;
    uint glintReg       = (g_ActorPsRegsB >>  8u) & 0xFFu;
    uint fpEpsReg       = (g_ActorPsRegsB >> 16u) & 0xFFu;
    uint tintedAlphaReg = (g_ActorPsRegsB >> 24u) & 0xFFu;

    float2 safeUv = (any(isnan(inp.uv0)) || any(isinf(inp.uv0))) ? float2(0.0f, 0.0f) : inp.uv0;

    // 1. Sample primary albedo texture (t0) & apply exact DXIL MatColor/MatColor0 (rgba)
    float4 col = hasTex0 ? g_ActorAlbedoTex.Sample(g_PointClamp, safeUv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    float3 rawTexRgb = col.rgb;
    if (hasCb1 && matColReg < 24u) {
        float4 matCol = g_FragRegs[matColReg];
        if (!any(isnan(matCol)) && !any(isinf(matCol))) {
            col *= matCol;
        }
    }

    // 2. Secondary texture (t1): exact DXIL ActorTint dye-mask blend or MaskedMultitexture blend
    if (matKind == 2u && hasTex1) {
        float4 t1 = g_ActorSecondaryTex.Sample(g_PointClamp, safeUv);
        float3 tintRgb = float3(1.0f, 1.0f, 1.0f);
        if (hasCb1 && tintReg < 24u) {
            float4 tv = g_FragRegs[tintReg];
            if (!any(isnan(tv)) && !any(isinf(tv))) tintRgb = tv.rgb;
        }
        col.rgb = lerp(col.rgb, t1.rgb * tintRgb, t1.a);
        col.a   = max(0.0f, col.a) + t1.a;
    } else if (matKind != 3u && hasTex0 && hasTex1) {
        float4 t1 = g_ActorSecondaryTex.Sample(g_PointClamp, safeUv);
        float useT0 = (((t1.r + t1.g + t1.b) * (1.0f - t1.a)) > 0.0f) ? 1.0f : 0.0f;
        col = lerp(t1, col, useT0);
    }

    // 3. Exact DXIL alpha test (ONLY on PSOs whose PS actually invokes dx.op.discard; ZERO COLOR0.a discard!)
    if (hasDiscard) {
        if (useDiscardVal) {
            float discVal = 0.5f;
            if (hasCb1 && fpEpsReg < 24u) {
                float dv = g_FragRegs[fpEpsReg].x;
                if (!isnan(dv) && !isinf(dv)) discVal = dv;
            }
            if (col.a <= discVal) discard;
        } else {
            float aTest = col.a;
            if (hasCb1 && tintedAlphaReg < 24u && ovReg < 24u) {
                float ta = g_FragRegs[tintedAlphaReg].x;
                float oa = g_FragRegs[ovReg].a;
                if (!isnan(ta) && !isinf(ta) && !isnan(oa) && !isinf(oa)) {
                    aTest = lerp(aTest, aTest * oa, ta);
                }
            }
            float fpEps = 0.5f;
            if (hasCb1 && fpEpsReg < 24u) {
                float fe = g_FragRegs[fpEpsReg].x;
                if (!isnan(fe) && !isinf(fe)) fpEps = fe;
            }
            if (aTest < fpEps) discard;
        }
    }

    // 4. Exact DXIL ChangeColor / MultiplicativeTintColor modulation (Actor / ActorBase / Entity)
    if (matKind != 2u && hasCb1) {
        if (changeReg < 24u && tintReg < 24u) {
            float4 ch = g_FragRegs[changeReg];
            float4 tn = g_FragRegs[tintReg];
            if (!any(isnan(ch)) && !any(isinf(ch)) && !any(isnan(tn)) && !any(isinf(tn))) {
                col.rgb = lerp(col.r * ch.rgb, col.g * tn.rgb, ceil(col.g));
            }
        } else if (changeReg < 24u) {
            float4 ch = g_FragRegs[changeReg];
            if (!any(isnan(ch)) && !any(isinf(ch))) {
                col.rgb = lerp(col.rgb, col.rgb * ch.rgb, col.a);
            }
        }
    }

    // 5. Exact DXIL ColorBased sRGB vertex color modulation: lerp(1.0, COLOR0.rgb, ColorBased.x)
    if (hasCb1 && cbReg < 24u) {
        float cbW = g_FragRegs[cbReg].x;
        if (!isnan(cbW) && !isinf(cbW)) {
            col.rgb *= lerp(float3(1.0f, 1.0f, 1.0f), inp.vtxColorSrgb, saturate(cbW));
        }
    }

    float  anLenSq = dot(inp.worldNormal, inp.worldNormal);
    float3 worldN  = (anLenSq > 1e-6f && !any(isnan(inp.worldNormal)) && !any(isinf(inp.worldNormal)))
        ? (inp.worldNormal * rsqrt(anLenSq))
        : float3(0.0f, 1.0f, 0.0f);
    // Guarantee outward camera-facing world normals in colortex3 (DLSS-RR guide) & semanticMat even on
    // mirrored/negative-scale Minecraft entity bones (chests, hanging signs, capes, double-sided quads).
    if (dot(worldN, -inp.currRelPos) < 0.0f) {
        worldN = -worldN;
    }

    float roughness  = clamp(float(inp.packedPbr & 0xFFu) * (1.0f / 255.0f), 0.04f, 1.0f);
    float metalness  = float((inp.packedPbr >> 8u) & 0xFFu) * (1.0f / 255.0f);
    float emissive   = float((inp.packedPbr >> 16u) & 0xFFu) * (1.0f / 255.0f);
    float subsurface = float((inp.packedPbr >> 24u) & 0xFFu) * (1.0f / 255.0f);

    uint entityId16  = inp.blockOrEntId & 0xFFFFu;
    uint actorFlags  = (inp.blockOrEntId >> 16u) & 0xFFFFu;
    bool isEntity    = isEntityFlag || (matKind == 1u) || ((actorFlags & 2u) != 0u);

    // 6. ActorGlint shimmer (uses exact reflected GlintColor register + optional t1)
    if (matKind == 3u) {
        float3 gRgb = float3(0.45f, 0.22f, 0.72f);
        if (hasCb1 && glintReg < 24u) {
            float4 gc = g_FragRegs[glintReg];
            if (!any(isnan(gc)) && !any(isinf(gc)) && dot(gc.rgb, gc.rgb) > 1e-4f) {
                gRgb = saturate(gc.rgb);
            }
        }
        float gTime = float(g_FrameIndex & 0xFFFFu) * 0.008f;
        float glintMask = 0.35f;
        if (hasTex1) {
            float2 gUv1 = frac(safeUv * 2.0f + float2(gTime, gTime * 0.65f));
            float2 gUv2 = frac(safeUv * 2.0f + float2(-gTime * 0.8f, gTime * 0.5f));
            float3 g1 = g_ActorSecondaryTex.Sample(g_LinearClamp, gUv1).rgb;
            float3 g2 = g_ActorSecondaryTex.Sample(g_LinearClamp, gUv2).rgb;
            glintMask = saturate(dot(g1 + g2, float3(0.333f, 0.333f, 0.333f)) * 0.55f);
        } else {
            glintMask = 0.25f + 0.25f * sin((safeUv.x + safeUv.y) * 18.0f + gTime * 12.0f);
        }
        col.rgb  = saturate(col.rgb + gRgb * (glintMask * 0.55f));
        emissive = max(emissive, glintMask * 0.38f);
    }

    // 7. Exact DXIL OverlayColor (hurt flash / creeper swell / TNT blink)
    if (hasCb1 && ovReg < 24u) {
        float4 ovCol = g_FragRegs[ovReg];
        if (!any(isnan(ovCol)) && !any(isinf(ovCol)) && ovCol.a > 0.001f && ovCol.a <= 1.0f) {
            col.rgb = lerp(col.rgb, saturate(ovCol.rgb), saturate(ovCol.a));
        }
    }

    // 8. Ender chest glowing emerald-teal eye ring (verified against retail 64x64 ender.png + ender_mers.tga:
    //    exact 40 emissive pixels live in x=[17..24], y=[34..41] -> u=[0.260..0.398], v=[0.525..0.648])
    //    & metallic copper chest/trim PBR classification.
    if (hasTex0) {
        float3 s = rawTexRgb;
        bool inEnderRingUv = (texW == 64u && texH == 64u) &&
                             (safeUv.x >= 0.255f && safeUv.x <= 0.405f && safeUv.y >= 0.520f && safeUv.y <= 0.655f);
        bool isEnderRingCol = (s.g > s.r + 0.045f && s.g >= s.b - 0.02f && s.g > 0.14f);
        if (inEnderRingUv && isEnderRingCol) {
            emissive  = max(emissive, 0.90f);
            roughness = min(roughness, 0.30f);
            col.rgb   = saturate(max(col.rgb, float3(0.24f, 0.68f, 0.52f)));
        } else if (isEntity &&
                   ((s.r > 0.62f && s.g > 0.34f && s.g < 0.56f && s.b > 0.22f && s.b < 0.44f && (s.r - s.b) > 0.22f) ||
                    (s.g > 0.45f && s.b > 0.38f && s.r > 0.22f && s.r < 0.48f && s.g > s.r * 1.18f))) {
            // Copper / weathered-copper chest metallic specular
            metalness = max(metalness, 0.72f);
            roughness = min(roughness, 0.34f);
        }
    }

    uint matFlags = 0u;
    if (emissive > 0.02f) {
        uint tier = (uint)clamp(round(emissive * 15.0f), 1.0f, 15.0f);
        matFlags |= (tier & MAT_EMISSIVE_TIER_MASK);
    }
    if ((actorFlags & 1u) != 0u) {
        matFlags |= MAT_FLAG_FIRST_PERSON_HAND;
    }

    float3 linearAlbedo = SrgbToLinear(saturate(col.rgb));
    if (any(isnan(linearAlbedo)) || any(isinf(linearAlbedo))) {
        linearAlbedo = float3(0.5f, 0.5f, 0.5f);
    }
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
