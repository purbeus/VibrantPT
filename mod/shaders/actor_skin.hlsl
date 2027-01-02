// VibrantPT GPU ActorPrepass / SimpleActor Skinning Compute Shader (cs_6_5, w60 + Track 2 Phase B)
// Transforms captured Actor/Entity VB/IB + VertexUniforms (cb1) into:
//   - u0 (g_OutVerts):     camera-relative float3 triangles for per-frame PREFER_FAST_BUILD dynamic entity BLAS
//   - u1 (g_OutGbufVerts): 64-byte ActorGbufVertex structs (currPosRel, prevPosRel, worldNormal, uv0, color, PBR)
//                          for direct zero-readback SimpleGBufferFrontend unified G-buffer rasterization!

cbuffer ActorSkinConstants : register(b0, space0) {
    uint  g_TriCount;
    uint  g_StartIndex;
    int   g_BaseVertex;
    uint  g_StartInstance;
    uint  g_IndexCountPerInst;
    uint  g_IsIndexed;
    uint  g_Is16BitIndex;
    uint  g_IsInstanced;
    uint  g_VbStride;
    uint  g_VbSizeBytes;
    uint  g_PosOffset;
    uint  g_PosFmt;       // 0=R32G32B32_FLOAT, 1=R16G16B16A16_FLOAT, 2=R16G16B16A16_SNORM
    uint  g_BoneOffset;
    uint  g_BoneFmt;      // 0=R32_SINT/UINT, 1=R16_SINT/UINT, 2=R8G8B8A8_UINT, 3=R32_FLOAT
    uint  g_HasBone;
    uint  g_IbSizeBytes;
    uint  g_InstStride;
    uint  g_InstSizeBytes;
    uint  g_InstOff0;     // TEXCOORD7 (row 0)
    uint  g_InstOff1;     // TEXCOORD6 (row 1)
    uint  g_InstOff2;     // TEXCOORD5 (row 2)
    uint  g_OutTriOffset;
    uint  g_CoordMode;    // 0=camera-relative (RenderDragon default), 1=world-space
    uint  g_BonesRegOff;  // 24 (928B CB), 28 (1504B CB), 27 (Simple Actor*), 22 (Simple Entity)
    float g_CamDeltaX;    // currCamPos.x - prevCamPos.x (for world-stationary prevPosRel)
    float g_CamDeltaY;
    float g_CamDeltaZ;
    uint  g_ModelRegOff;  // u_model[0] cbuffer register offset (8=VV/ActorBase, 10=Simple Actor*, 2=Simple Entity)
    uint  g_NormOffset;
    uint  g_NormFmt;      // 0=R8G8B8A8_SNORM, 1=R32G32B32_FLOAT, 2=R16G16B16A16_SNORM, 3=R16G16B16A16_FLOAT, 4=R8G8B8A8_UNORM
    uint  g_UvOffset;
    uint  g_UvFmt;        // 0=R32G32_FLOAT, 1=R16G16_UNORM, 2=R16G16_FLOAT
    uint  g_ColorOffset;
    uint  g_ColorFmt;     // 0=R8G8B8A8_UNORM, 1=R32G32B32A32_FLOAT, 2=R16G16B16A16_UNORM
    uint  g_AttrFlags;    // bit0=hasNorm, bit1=hasUv, bit2=hasColor, bit3=writeGbuf, bit4=isEntityMat
    uint  g_UvAnimRegOff; // 61 (Simple Actor*), 55 (Simple Entity), 0xFFFFFFFF if none
    uint  g_GbufTriOffset;
    uint  g_PackedPbr;    // [0..7]=rough8, [8..15]=metal8, [16..23]=emissive8, [24..31]=sss8
};

cbuffer MojangVertexUniforms : register(b1, space0) {
    float4 g_Regs[96]; // 1536 bytes: u_proj, u_view, u_model, Bones, UVAnimation...
};

ByteAddressBuffer   g_VertexBuf    : register(t0, space0);
ByteAddressBuffer   g_IndexBuf     : register(t1, space0);
ByteAddressBuffer   g_InstBuf      : register(t2, space0);
RWByteAddressBuffer g_OutVerts     : register(u0, space0);
RWByteAddressBuffer g_OutGbufVerts : register(u1, space0);

uint LoadIndexSafe(uint idxPos) {
    if (g_IsIndexed == 0u) {
        return idxPos;
    }
    if (g_Is16BitIndex != 0u) {
        uint byteOff = idxPos * 2u;
        if (byteOff + 2u > g_IbSizeBytes) return 0u;
        uint aligned = byteOff & ~3u;
        uint word = g_IndexBuf.Load(aligned);
        uint val = ((byteOff & 2u) != 0u) ? (word >> 16u) : (word & 0xFFFFu);
        return uint(max(int(val) + g_BaseVertex, 0));
    } else {
        uint byteOff = idxPos * 4u;
        if (byteOff + 4u > g_IbSizeBytes) return 0u;
        uint val = g_IndexBuf.Load(byteOff);
        return uint(max(int(val) + g_BaseVertex, 0));
    }
}

float3 LoadPosSafe(uint vBase) {
    uint off = vBase + g_PosOffset;
    if (g_PosFmt == 0u) {
        if (off + 12u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        return asfloat(g_VertexBuf.Load3(off));
    } else if (g_PosFmt == 1u) {
        if (off + 8u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint2 raw = g_VertexBuf.Load2(off);
        return float3(
            f16tof32(raw.x & 0xFFFFu),
            f16tof32(raw.x >> 16u),
            f16tof32(raw.y & 0xFFFFu)
        );
    } else {
        if (off + 8u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint2 raw = g_VertexBuf.Load2(off);
        int x = (int(raw.x << 16u)) >> 16;
        int y = (int(raw.x)) >> 16;
        int z = (int(raw.y << 16u)) >> 16;
        return float3(x, y, z) * (1.0 / 32767.0);
    }
}

float3 LoadNormSafe(uint vBase) {
    uint off = vBase + g_NormOffset;
    if (g_NormFmt == 0u) {
        // R8G8B8A8_SNORM
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint w = g_VertexBuf.Load(aligned);
        int x = (int(w << 24u)) >> 24;
        int y = (int(w << 16u)) >> 24;
        int z = (int(w <<  8u)) >> 24;
        return float3(x, y, z) * (1.0 / 127.0);
    } else if (g_NormFmt == 1u) {
        // R32G32B32_FLOAT
        if (off + 12u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        return asfloat(g_VertexBuf.Load3(off));
    } else if (g_NormFmt == 2u) {
        // R16G16B16A16_SNORM
        if (off + 8u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint2 raw = g_VertexBuf.Load2(off);
        int x = (int(raw.x << 16u)) >> 16;
        int y = (int(raw.x)) >> 16;
        int z = (int(raw.y << 16u)) >> 16;
        return float3(x, y, z) * (1.0 / 32767.0);
    } else if (g_NormFmt == 3u) {
        // R16G16B16A16_FLOAT
        if (off + 8u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint2 raw = g_VertexBuf.Load2(off);
        return float3(f16tof32(raw.x & 0xFFFFu), f16tof32(raw.x >> 16u), f16tof32(raw.y & 0xFFFFu));
    } else if (g_NormFmt == 4u) {
        // R8G8B8A8_UNORM (encoded as [0..1] -> [-1..1])
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint w = g_VertexBuf.Load(aligned);
        return float3(float(w & 0xFFu), float((w >> 8u) & 0xFFu), float((w >> 16u) & 0xFFu)) * (2.0 / 255.0) - 1.0;
    } else {
        // R10G10B10A2_UNORM (encoded as [0..1] -> [-1..1])
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return float3(0.0, 0.0, 0.0);
        uint w = g_VertexBuf.Load(aligned);
        return float3(float(w & 1023u), float((w >> 10u) & 1023u), float((w >> 20u) & 1023u)) * (2.0 / 1023.0) - 1.0;
    }
}

float2 LoadUvSafe(uint vBase) {
    uint off = vBase + g_UvOffset;
    if (g_UvFmt == 0u) {
        // R32G32_FLOAT
        if (off + 8u > g_VbSizeBytes) return float2(0.0, 0.0);
        return asfloat(g_VertexBuf.Load2(off));
    } else if (g_UvFmt == 1u) {
        // R16G16_UNORM
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return float2(0.0, 0.0);
        uint w = g_VertexBuf.Load(aligned);
        return float2(float(w & 0xFFFFu), float(w >> 16u)) * (1.0 / 65535.0);
    } else {
        // R16G16_FLOAT
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return float2(0.0, 0.0);
        uint w = g_VertexBuf.Load(aligned);
        return float2(f16tof32(w & 0xFFFFu), f16tof32(w >> 16u));
    }
}

uint LoadColorSafe(uint vBase) {
    uint off = vBase + g_ColorOffset;
    if (g_ColorFmt == 0u) {
        // R8G8B8A8_UNORM
        uint aligned = off & ~3u;
        if (aligned + 4u > g_VbSizeBytes) return 0xFFFFFFFFu;
        return g_VertexBuf.Load(aligned);
    } else if (g_ColorFmt == 1u) {
        // R32G32B32A32_FLOAT
        if (off + 16u > g_VbSizeBytes) return 0xFFFFFFFFu;
        float4 c = saturate(asfloat(g_VertexBuf.Load4(off)));
        uint r = uint(round(c.r * 255.0)) & 0xFFu;
        uint g = uint(round(c.g * 255.0)) & 0xFFu;
        uint b = uint(round(c.b * 255.0)) & 0xFFu;
        uint a = uint(round(c.a * 255.0)) & 0xFFu;
        return r | (g << 8u) | (b << 16u) | (a << 24u);
    } else {
        // R16G16B16A16_UNORM
        if (off + 8u > g_VbSizeBytes) return 0xFFFFFFFFu;
        uint2 raw = g_VertexBuf.Load2(off);
        uint r = (raw.x & 0xFFFFu) >> 8u;
        uint g = (raw.x >> 16u) >> 8u;
        uint b = (raw.y & 0xFFFFu) >> 8u;
        uint a = (raw.y >> 16u) >> 8u;
        return r | (g << 8u) | (b << 16u) | (a << 24u);
    }
}

uint LoadBoneSafe(uint vBase) {
    if (g_HasBone == 0u) return 0u;
    uint off = vBase + g_BoneOffset;
    uint aligned = off & ~3u;
    if (aligned + 4u > g_VbSizeBytes) return 0u;
    uint w = g_VertexBuf.Load(aligned);
    uint rawBone = 0u;
    if (g_BoneFmt == 0u) {
        rawBone = w;
    } else if (g_BoneFmt == 1u) {
        rawBone = ((off & 2u) != 0u) ? (w >> 16u) : (w & 0xFFFFu);
    } else if (g_BoneFmt == 2u) {
        uint shift = (off & 3u) * 8u;
        rawBone = (w >> shift) & 0xFFu;
    } else {
        rawBone = uint(max(asfloat(w), 0.0));
    }
    return min(rawBone, 7u);
}

// Column-major 4x4 * float4(p, w): c0*p.x + c1*p.y + c2*p.z + c3*w
float4 MulColMajor(float4 c0, float4 c1, float4 c2, float4 c3, float4 v) {
    return c0 * v.x + c1 * v.y + c2 * v.z + c3 * v.w;
}

[numthreads(64, 1, 1)]
void CSActorSkin(uint3 dtid : SV_DispatchThreadID) {
    uint tid = dtid.x;
    if (tid >= g_TriCount) return;

    uint trisPerInst = max(g_IndexCountPerInst / 3u, 1u);
    uint instIdx     = tid / trisPerInst;
    uint localTri    = tid - instIdx * trisPerInst;
    uint baseIdx     = g_StartIndex + localTri * 3u;

    float4 instRow0 = float4(1.0, 0.0, 0.0, 0.0);
    float4 instRow1 = float4(0.0, 1.0, 0.0, 0.0);
    float4 instRow2 = float4(0.0, 0.0, 1.0, 0.0);
    if (g_IsInstanced != 0u && g_InstStride >= 48u) {
        uint ib = (g_StartInstance + instIdx) * g_InstStride;
        if (ib + max(g_InstOff0, max(g_InstOff1, g_InstOff2)) + 16u <= g_InstSizeBytes) {
            instRow0 = asfloat(g_InstBuf.Load4(ib + g_InstOff0));
            instRow1 = asfloat(g_InstBuf.Load4(ib + g_InstOff1));
            instRow2 = asfloat(g_InstBuf.Load4(ib + g_InstOff2));
        }
    }

    bool hasNorm    = (g_AttrFlags & 1u) != 0u;
    bool hasUv      = (g_AttrFlags & 2u) != 0u;
    bool hasColor   = (g_AttrFlags & 4u) != 0u;
    bool writeGbuf  = (g_AttrFlags & 8u) != 0u;
    bool isEntity   = (g_AttrFlags & 16u) != 0u;

    float4 uvAnim = float4(0.0, 0.0, 1.0, 1.0);
    if (writeGbuf && g_UvAnimRegOff < 96u) {
        float4 rawUva = g_Regs[g_UvAnimRegOff];
        if (!any(isnan(rawUva)) && !any(isinf(rawUva)) && dot(rawUva.zw, rawUva.zw) > 1e-4 &&
            abs(rawUva.z) <= 16.0 && abs(rawUva.w) <= 16.0 && abs(rawUva.x) <= 16.0 && abs(rawUva.y) <= 16.0) {
            uvAnim = rawUva;
        }
    }

    float3 outP[3];
    float3 outN[3];
    float2 outUv[3];
    uint   outCol[3];
    bool   valid = true;

    [unroll]
    for (uint k = 0u; k < 3u; ++k) {
        uint vIdx = LoadIndexSafe(baseIdx + k);
        uint vOff = vIdx * g_VbStride;
        float3 localPos = LoadPosSafe(vOff);
        if (any(isnan(localPos)) || any(isinf(localPos))) {
            valid = false;
        }

        float3 localN = (writeGbuf && hasNorm) ? LoadNormSafe(vOff) : float3(0.0, 0.0, 0.0);
        if (any(isnan(localN)) || any(isinf(localN))) {
            localN = float3(0.0, 0.0, 0.0);
        }

        float4 skinned  = float4(localPos, 1.0);
        float3 skinnedN = localN;
        if (g_HasBone != 0u) {
            uint boneIdx = LoadBoneSafe(vOff);
            uint bReg    = g_BonesRegOff + boneIdx * 4u;
            float4 bc0   = g_Regs[bReg + 0u];
            float4 bc1   = g_Regs[bReg + 1u];
            float4 bc2   = g_Regs[bReg + 2u];
            float4 bc3   = g_Regs[bReg + 3u];
            float  bDiag = dot(bc0.xyz, bc0.xyz) + dot(bc1.xyz, bc1.xyz) + dot(bc2.xyz, bc2.xyz);
            if (any(isnan(bc0)) || any(isnan(bc1)) || any(isnan(bc2)) || any(isnan(bc3)) ||
                any(isinf(bc0)) || any(isinf(bc1)) || any(isinf(bc2)) || any(isinf(bc3)) ||
                bDiag < 1e-5 ||
                dot(bc0.xyz, bc0.xyz) > 256.0 || dot(bc1.xyz, bc1.xyz) > 256.0 || dot(bc2.xyz, bc2.xyz) > 256.0) {
                valid = false;
            }
            skinned = MulColMajor(bc0, bc1, bc2, bc3, skinned);
            if (writeGbuf) {
                skinnedN = bc0.xyz * localN.x + bc1.xyz * localN.y + bc2.xyz * localN.z;
            }
        }

        float3 relPos;
        float3 worldN;
        if (g_IsInstanced != 0u) {
            relPos = float3(dot(instRow0, skinned), dot(instRow1, skinned), dot(instRow2, skinned));
            worldN = float3(dot(instRow0.xyz, skinnedN), dot(instRow1.xyz, skinnedN), dot(instRow2.xyz, skinnedN));
        } else {
            uint   mReg  = min(g_ModelRegOff, 92u);
            float4 mc0   = g_Regs[mReg + 0u];
            float4 mc1   = g_Regs[mReg + 1u];
            float4 mc2   = g_Regs[mReg + 2u];
            float4 mc3   = g_Regs[mReg + 3u];
            float  mDiag = dot(mc0.xyz, mc0.xyz) + dot(mc1.xyz, mc1.xyz) + dot(mc2.xyz, mc2.xyz);
            if (any(isnan(mc0)) || any(isnan(mc1)) || any(isnan(mc2)) || any(isnan(mc3)) ||
                any(isinf(mc0)) || any(isinf(mc1)) || any(isinf(mc2)) || any(isinf(mc3)) ||
                mDiag < 1e-5) {
                valid = false;
            }
            float4 wp = MulColMajor(mc0, mc1, mc2, mc3, skinned);
            relPos = wp.xyz;
            worldN = mc0.xyz * skinnedN.x + mc1.xyz * skinnedN.y + mc2.xyz * skinnedN.z;
        }

        if (any(isnan(relPos)) || any(isinf(relPos)) || any(abs(relPos) > 128.0)) {
            valid = false;
        }
        outP[k] = relPos;
        outN[k] = worldN;

        if (writeGbuf) {
            float2 uv = hasUv ? LoadUvSafe(vOff) : float2(0.0, 0.0);
            if (any(isnan(uv)) || any(isinf(uv))) uv = float2(0.0, 0.0);
            outUv[k]  = uv * uvAnim.zw + uvAnim.xy;
            outCol[k] = hasColor ? LoadColorSafe(vOff) : 0xFFFFFFFFu;
        } else {
            outUv[k]  = float2(0.0, 0.0);
            outCol[k] = 0xFFFFFFFFu;
        }
    }

    // Anti-stretch guard — collapse any corrupted/stale-CBV triangle with edge > 6m
    if (valid) {
        float e01 = length(outP[1] - outP[0]);
        float e12 = length(outP[2] - outP[1]);
        float e20 = length(outP[0] - outP[2]);
        if (max(e01, max(e12, e20)) > 6.0) {
            valid = false;
        }
    }

    if (!valid) {
        outP[0] = float3(0.0, 0.0, 0.0);
        outP[1] = float3(0.0, 0.0, 0.0);
        outP[2] = float3(0.0, 0.0, 0.0);
    }

    // 1. Write 36-byte BLAS triangle (u0)
    uint outByte = (g_OutTriOffset + tid) * 36u;
    g_OutVerts.Store3(outByte +  0u, asuint(outP[0]));
    g_OutVerts.Store3(outByte + 12u, asuint(outP[1]));
    g_OutVerts.Store3(outByte + 24u, asuint(outP[2]));

    // 2. Write 3 x 64-byte ActorGbufVertex structs (u1) when Simple-Mode unified actor G-buffer is active
    if (writeGbuf) {
        float3 faceCross = cross(outP[1] - outP[0], outP[2] - outP[0]);
        float  fcLenSq   = dot(faceCross, faceCross);
        float3 faceN     = (fcLenSq > 1e-10) ? (faceCross * rsqrt(fcLenSq)) : float3(0.0, 1.0, 0.0);
        float3 camDelta  = float3(g_CamDeltaX, g_CamDeltaY, g_CamDeltaZ);
        uint   entIdWord = isEntity ? (2u << 16u) : 0u; // bit1=isEntityMat

        [unroll]
        for (uint k = 0u; k < 3u; ++k) {
            float3 n = outN[k];
            float  nLenSq = dot(n, n);
            n = (nLenSq > 1e-6) ? (n * rsqrt(nLenSq)) : faceN;
            float3 prevP = valid ? (outP[k] + camDelta) : float3(0.0, 0.0, 0.0);

            uint vByte = ((g_GbufTriOffset + tid) * 3u + k) * 64u;
            g_OutGbufVerts.Store4(vByte +  0u, uint4(asuint(outP[k]), valid ? outCol[k] : 0u));
            g_OutGbufVerts.Store4(vByte + 16u, uint4(asuint(prevP),   g_PackedPbr));
            g_OutGbufVerts.Store4(vByte + 32u, uint4(asuint(n),       entIdWord));
            g_OutGbufVerts.Store4(vByte + 48u, uint4(asuint(outUv[k]), valid ? 1u : 0u, 0u));
        }
    }
}
