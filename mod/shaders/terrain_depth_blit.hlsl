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
