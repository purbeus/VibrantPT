#pragma once

#include <cstddef>
#include <cstdint>

namespace vibrantpt::dxr {

/// Exact DXIL (SM6+) shader reflection parsed directly from the DXBC STAT + DXIL
/// LLVM 3.7 bitcode chunks with zero external DLL dependencies and zero heuristics.
struct DxilShaderReflection {
    static constexpr uint8_t kNoReg = 0xFFu;

    bool    valid         = false;
    bool    hasDiscard    = false; // dx.op.discard declared in module
    uint8_t srvMask       = 0u;    // bit0=t0, bit1=t1, bit2=t2 declared in dx.resources

    // VertexUniforms (b0) register offsets (in 16-byte float4 registers, kNoReg if absent)
    uint8_t vsModelReg    = kNoReg; // u_model
    uint8_t vsBonesReg    = kNoReg; // Bones
    uint8_t vsUvAnimReg   = kNoReg; // UVAnimation
    bool    vsHasUvScale  = false;  // UVScale (Entity glint VS leaves TEXCOORD0 raw)
    bool    vsHasPrevWorld = false; // PrevWorld (Vibrant Visuals 1504B ActorPrepass CB)

    // FragmentUniforms (b1) register offsets (in 16-byte float4 registers, kNoReg if absent)
    uint8_t psOverlayReg      = kNoReg; // OverlayColor
    uint8_t psColorBasedReg   = kNoReg; // ColorBased
    uint8_t psMatColorReg     = kNoReg; // MatColor or MatColor0
    uint8_t psChangeColorReg  = kNoReg; // ChangeColor
    uint8_t psTintColorReg    = kNoReg; // MultiplicativeTintColor
    uint8_t psGlintColorReg   = kNoReg; // GlintColor
    uint8_t psDiscardValReg   = kNoReg; // DiscardValue (Entity)
    uint8_t psFpEpsilonReg    = kNoReg; // ActorFPEpsilon (Actor*)
    uint8_t psTintedAlphaReg  = kNoReg; // TintedAlphaTestEnabled (Actor*)
    uint8_t psUseAlphaRewReg  = kNoReg; // UseAlphaRewrite (Actor*)
};

/// Parses DXBC STAT + DXIL chunks and fills `out` with exact register offsets, SRV mask, and discard flag.
/// Returns true if a valid DXIL chunk was parsed; false for legacy SHEX/SHDR or malformed blobs.
bool ReflectDxilShader(const void* bytecode, size_t byteLength, DxilShaderReflection& out) noexcept;

} // namespace vibrantpt::dxr
