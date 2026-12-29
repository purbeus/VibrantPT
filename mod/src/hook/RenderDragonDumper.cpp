#include "hook/RenderDragonDumper.h"
#include "core/LogDir.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3dcommon.h>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace vibrantpt::hook {

namespace {

const char* GetTriggerPath() noexcept {
    static const std::string p = [] {
        char tmp[MAX_PATH]{};
        vibrantpt::core::GetLogDirA(MAX_PATH, tmp);
        return std::string(tmp) + "vibrantpt_trigger_rd_dump.txt";
    }();
    return p.c_str();
}

const char* GetDumpLogPath() noexcept {
    static const std::string p = [] {
        char tmp[MAX_PATH]{};
        vibrantpt::core::GetLogDirA(MAX_PATH, tmp);
        return std::string(tmp) + "vibrantpt_rd_dump.log";
    }();
    return p.c_str();
}

std::string GetStampedDumpLogPath(uint32_t frameIdx) {
    char tmp[MAX_PATH]{};
    vibrantpt::core::GetLogDirA(MAX_PATH, tmp);
    char fname[64]{};
    std::snprintf(fname, sizeof(fname), "vibrantpt_rd_dump_f%u.log", frameIdx);
    return std::string(tmp) + fname;
}

std::string QueryDebugName(ID3D12Resource* res) noexcept {
    if (res == nullptr) return {};
    char bufA[256]{};
    UINT szA = sizeof(bufA) - 1u;
    if (SUCCEEDED(res->GetPrivateData(WKPDID_D3DDebugObjectName, &szA, bufA)) && szA > 0u) {
        bufA[sizeof(bufA) - 1u] = '\0';
        return std::string(bufA);
    }
    wchar_t bufW[256]{};
    UINT    szW = sizeof(bufW) - sizeof(wchar_t);
    if (SUCCEEDED(res->GetPrivateData(WKPDID_D3DDebugObjectNameW, &szW, bufW)) && szW >= sizeof(wchar_t)) {
        bufW[255] = L'\0';
        char utf8[512]{};
        const int n = WideCharToMultiByte(CP_UTF8, 0, bufW, -1, utf8, sizeof(utf8), nullptr, nullptr);
        if (n > 1) return std::string(utf8);
    }
    return {};
}

std::string FormatResourceState(D3D12_RESOURCE_STATES s) {
    if (s == D3D12_RESOURCE_STATE_COMMON) return "COMMON";
    std::string out;
    auto add = [&](D3D12_RESOURCE_STATES bit, const char* name) {
        if ((s & bit) == bit) {
            if (!out.empty()) out += "|";
            out += name;
        }
    };
    add(D3D12_RESOURCE_STATE_RENDER_TARGET, "RT");
    add(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "UAV");
    add(D3D12_RESOURCE_STATE_DEPTH_WRITE, "DEPTH_W");
    add(D3D12_RESOURCE_STATE_DEPTH_READ, "DEPTH_R");
    add(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "NON_PS_SRV");
    add(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "PS_SRV");
    add(D3D12_RESOURCE_STATE_COPY_DEST, "COPY_DST");
    add(D3D12_RESOURCE_STATE_COPY_SOURCE, "COPY_SRC");
    if (out.empty()) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%X", static_cast<unsigned>(s));
        return std::string(buf);
    }
    return out;
}

const char* TopologyName(D3D12_PRIMITIVE_TOPOLOGY_TYPE t) noexcept {
    switch (t) {
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED: return "UNDEF";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:     return "POINT";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:      return "LINE";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:  return "TRI";
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:     return "PATCH";
    default:                                      return "?";
    }
}

const char* BlendName(D3D12_BLEND b) noexcept {
    switch (b) {
    case D3D12_BLEND_ZERO:             return "0";
    case D3D12_BLEND_ONE:              return "1";
    case D3D12_BLEND_SRC_COLOR:        return "SRC_C";
    case D3D12_BLEND_INV_SRC_COLOR:    return "INV_SRC_C";
    case D3D12_BLEND_SRC_ALPHA:        return "SRC_A";
    case D3D12_BLEND_INV_SRC_ALPHA:    return "INV_SRC_A";
    case D3D12_BLEND_DEST_ALPHA:       return "DST_A";
    case D3D12_BLEND_INV_DEST_ALPHA:   return "INV_DST_A";
    case D3D12_BLEND_DEST_COLOR:       return "DST_C";
    case D3D12_BLEND_INV_DEST_COLOR:   return "INV_DST_C";
    case D3D12_BLEND_SRC_ALPHA_SAT:    return "SRC_A_SAT";
    case D3D12_BLEND_BLEND_FACTOR:     return "BF";
    case D3D12_BLEND_INV_BLEND_FACTOR: return "INV_BF";
    case D3D12_BLEND_SRC1_COLOR:       return "SRC1_C";
    case D3D12_BLEND_INV_SRC1_COLOR:   return "INV_SRC1_C";
    case D3D12_BLEND_SRC1_ALPHA:       return "SRC1_A";
    case D3D12_BLEND_INV_SRC1_ALPHA:   return "INV_SRC1_A";
    default:                           return "?";
    }
}

const char* BlendOpName(D3D12_BLEND_OP op) noexcept {
    switch (op) {
    case D3D12_BLEND_OP_ADD:          return "ADD";
    case D3D12_BLEND_OP_SUBTRACT:     return "SUB";
    case D3D12_BLEND_OP_REV_SUBTRACT: return "RSUB";
    case D3D12_BLEND_OP_MIN:          return "MIN";
    case D3D12_BLEND_OP_MAX:          return "MAX";
    default:                          return "?";
    }
}

const char* CompFuncName(D3D12_COMPARISON_FUNC f) noexcept {
    switch (f) {
    case D3D12_COMPARISON_FUNC_NEVER:         return "NEVER";
    case D3D12_COMPARISON_FUNC_LESS:          return "LT";
    case D3D12_COMPARISON_FUNC_EQUAL:         return "EQ";
    case D3D12_COMPARISON_FUNC_LESS_EQUAL:    return "LE";
    case D3D12_COMPARISON_FUNC_GREATER:       return "GT";
    case D3D12_COMPARISON_FUNC_NOT_EQUAL:     return "NE";
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return "GE";
    case D3D12_COMPARISON_FUNC_ALWAYS:        return "ALWAYS";
    default:                                  return "?";
    }
}

const char* StencilOpName(D3D12_STENCIL_OP op) noexcept {
    switch (op) {
    case D3D12_STENCIL_OP_KEEP:     return "KEEP";
    case D3D12_STENCIL_OP_ZERO:     return "ZERO";
    case D3D12_STENCIL_OP_REPLACE:  return "REPL";
    case D3D12_STENCIL_OP_INCR_SAT: return "INCR_S";
    case D3D12_STENCIL_OP_DECR_SAT: return "DECR_S";
    case D3D12_STENCIL_OP_INVERT:   return "INV";
    case D3D12_STENCIL_OP_INCR:     return "INCR";
    case D3D12_STENCIL_OP_DECR:     return "DECR";
    default:                        return "?";
    }
}

const char* CullModeName(D3D12_CULL_MODE c) noexcept {
    switch (c) {
    case D3D12_CULL_MODE_NONE:  return "NONE";
    case D3D12_CULL_MODE_FRONT: return "FRONT";
    case D3D12_CULL_MODE_BACK:  return "BACK";
    default:                    return "?";
    }
}

const char* FillModeName(D3D12_FILL_MODE f) noexcept {
    switch (f) {
    case D3D12_FILL_MODE_WIREFRAME: return "WIRE";
    case D3D12_FILL_MODE_SOLID:     return "SOLID";
    default:                        return "?";
    }
}

bool IsSupportedProbeColorFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return true;
    default:
        return false;
    }
}

bool IsHdrFloatProbeFormat(DXGI_FORMAT fmt) noexcept {
    return fmt == DXGI_FORMAT_R11G11B10_FLOAT || fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

bool IsSupportedProbeDepthFormat(DXGI_FORMAT fmt, bool& outHasStencil) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        outHasStencil = true;
        return true;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        outHasStencil = false;
        return true;
    default:
        outHasStencil = false;
        return false;
    }
}

uint32_t BytesPerPixelForProbeFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
        return 8u;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return 4u;
    case DXGI_FORMAT_R16_FLOAT:
        return 2u;
    default:
        return 0u;
    }
}

float HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
    const uint32_t exp  = (static_cast<uint32_t>(h) & 0x7C00u) >> 10u;
    const uint32_t mant = (static_cast<uint32_t>(h) & 0x03FFu);
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 15u + 1u;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (e << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

float DecodeFloatBits(uint32_t expBits, uint32_t mantBits, uint32_t raw) noexcept {
    const uint32_t mantMask = (1u << mantBits) - 1u;
    const uint32_t expMask  = (1u << expBits) - 1u;
    const uint32_t exp      = (raw >> mantBits) & expMask;
    const uint32_t mant     = raw & mantMask;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = 0u;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 15u + 1u;
            const uint32_t implicitBit = 1u << mantBits;
            while ((m & implicitBit) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= mantMask;
            bits = (e << 23u) | (m << (23u - mantBits));
        }
    } else if (exp == expMask) {
        bits = 0x7F800000u | (mant << (23u - mantBits));
    } else {
        bits = ((exp + (127u - 15u)) << 23u) | (mant << (23u - mantBits));
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

void DecodeR11G11B10(uint32_t packed, float out[3]) noexcept {
    out[0] = DecodeFloatBits(5u, 6u, packed & 0x7FFu);
    out[1] = DecodeFloatBits(5u, 6u, (packed >> 11u) & 0x7FFu);
    out[2] = DecodeFloatBits(5u, 5u, (packed >> 22u) & 0x3FFu);
}

void DecodeOctNormal(float ox, float oy, float out[3]) noexcept {
    float x = ox;
    float y = oy;
    float z = 1.0f - std::fabs(x) - std::fabs(y);
    if (z < 0.0f) {
        const float oldX = x;
        x = (1.0f - std::fabs(y)) * (oldX >= 0.0f ? 1.0f : -1.0f);
        y = (1.0f - std::fabs(oldX)) * (y >= 0.0f ? 1.0f : -1.0f);
    }
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len > 1e-6f) {
        out[0] = x / len;
        out[1] = y / len;
        out[2] = z / len;
    } else {
        out[0] = 0.0f;
        out[1] = 1.0f;
        out[2] = 0.0f;
    }
}

const char* CardinalNormalCodeName(uint32_t code3) noexcept {
    switch (code3 & 7u) {
    case 0u: return "SMOOTH(0)";
    case 1u: return "+X(1)";
    case 2u: return "+Y(2)";
    case 3u: return "+Z(3)";
    case 4u: return "UNUSED(4)";
    case 5u: return "-X(5)";
    case 6u: return "-Y(6)";
    case 7u: return "-Z(7)";
    default: return "?";
    }
}

std::string DecodeProbePoint(DXGI_FORMAT fmt, const uint8_t* basePtr) {
    const uint32_t bpp = BytesPerPixelForProbeFormat(fmt);
    if (bpp == 0u || basePtr == nullptr) return "unsupported";

    // 4 pixels of 2x2 box: (0,0), (1,0), (0,1), (1,1) with RowPitch = 256
    const uint8_t* p00 = basePtr;
    const uint8_t* p10 = basePtr + bpp;
    const uint8_t* p01 = basePtr + 256u;
    const uint8_t* p11 = basePtr + 256u + bpp;
    const uint8_t* pts[4] = { p00, p10, p01, p11 };

    char buf[768]{};
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT: {
        uint16_t v[4]{};
        std::memcpy(v, p00, 8u);
        // Verified DXIL 64-bit layout:
        //   u.x: lo=emissive, hi=linearRoughness
        //   u.y: hi=blockLightR, lo=blockLightG
        //   u.z: hi=blockLightB, lo=blockLightM (RGBM range 6.0)
        //   u.w: bits0..7=skyLight, bit8=actorFlag(BlockLightColor.w), bits9..11=cardinalGeoN, bits12..15=topFlags
        const float    emissive  = static_cast<float>(v[0] & 0xFFu) / 255.0f;
        const float    roughness = static_cast<float>((v[0] >> 8u) & 0xFFu) / 255.0f;
        const float    blScale   = static_cast<float>(v[2] & 0xFFu) * (6.0f / 65025.0f);
        const float    blR       = static_cast<float>((v[1] >> 8u) & 0xFFu) * blScale;
        const float    blG       = static_cast<float>(v[1] & 0xFFu) * blScale;
        const float    blB       = static_cast<float>((v[2] >> 8u) & 0xFFu) * blScale;
        const float    skyLight  = static_cast<float>(v[3] & 0xFFu) / 255.0f;
        const uint32_t bit8      = (v[3] >> 8u) & 1u;
        const uint32_t cardCode  = (v[3] >> 9u) & 7u;
        const uint32_t top4      = (v[3] >> 12u) & 0xFu;
        std::snprintf(
            buf, sizeof(buf),
            "hex=[%04X %04X %04X %04X] emissive=%.4f rough=%.4f blockLightRGB=[%.3f %.3f %.3f] "
            "sky=%.4f(%u) bit8_actor=%u cardGeoN=%s top4=0x%X",
            v[0], v[1], v[2], v[3],
            emissive, roughness, blR, blG, blB,
            skyLight, static_cast<unsigned>(v[3] & 0xFFu),
            bit8, CardinalNormalCodeName(cardCode), top4
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
        float avg[4]{};
        for (int k = 0; k < 4; ++k) {
            for (int c = 0; c < 4; ++c) avg[c] += (pts[k][c] / 255.0f) * 0.25f;
        }
        const float a = p00[3] / 255.0f;
        const float metal = std::clamp((a - 128.0f / 255.0f) * (255.0f / 127.0f), 0.0f, 1.0f);
        const float sss   = std::clamp((127.0f / 255.0f - a) * (255.0f / 127.0f), 0.0f, 1.0f);
        std::snprintf(
            buf, sizeof(buf),
            "hex=[%02X %02X %02X %02X] unorm=[%.4f %.4f %.4f %.4f] metal=%.4f sss=%.4f avg2x2=[%.4f %.4f %.4f %.4f]",
            p00[0], p00[1], p00[2], p00[3],
            p00[0] / 255.0f, p00[1] / 255.0f, p00[2] / 255.0f, a,
            metal, sss,
            avg[0], avg[1], avg[2], avg[3]
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        uint16_t v[4]{};
        std::memcpy(v, p00, 8u);
        float f[4]{ HalfToFloat(v[0]), HalfToFloat(v[1]), HalfToFloat(v[2]), HalfToFloat(v[3]) };
        float n[3]{};
        DecodeOctNormal(f[0], f[1], n);
        std::snprintf(
            buf, sizeof(buf),
            "fp16=[%.5f %.5f %.5f %.5f] octN=[%.3f %.3f %.3f] mv=[%.5f %.5f]",
            f[0], f[1], f[2], f[3], n[0], n[1], n[2], f[2], f[3]
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R16G16B16A16_UNORM: {
        uint16_t v[4]{};
        std::memcpy(v, p00, 8u);
        std::snprintf(
            buf, sizeof(buf),
            "unorm16=[%.5f %.5f %.5f %.5f]",
            v[0] / 65535.0f, v[1] / 65535.0f, v[2] / 65535.0f, v[3] / 65535.0f
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R16G16B16A16_SNORM: {
        int16_t v[4]{};
        std::memcpy(v, p00, 8u);
        std::snprintf(
            buf, sizeof(buf),
            "snorm16=[%.5f %.5f %.5f %.5f]",
            std::max(-1.0f, v[0] / 32767.0f), std::max(-1.0f, v[1] / 32767.0f),
            std::max(-1.0f, v[2] / 32767.0f), std::max(-1.0f, v[3] / 32767.0f)
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R16G16_FLOAT: {
        uint16_t v[2]{};
        std::memcpy(v, p00, 4u);
        std::snprintf(buf, sizeof(buf), "fp16x2=[%.5f %.5f]", HalfToFloat(v[0]), HalfToFloat(v[1]));
        return std::string(buf);
    }
    case DXGI_FORMAT_R16_FLOAT: {
        uint16_t v = 0u;
        std::memcpy(&v, p00, 2u);
        std::snprintf(buf, sizeof(buf), "f=%.6f", HalfToFloat(v));
        return std::string(buf);
    }
    case DXGI_FORMAT_R32_FLOAT: {
        float    f   = 0.0f;
        uint32_t raw = 0u;
        std::memcpy(&f, p00, 4u);
        std::memcpy(&raw, p00, 4u);
        std::snprintf(buf, sizeof(buf), "f=%.6f (0x%08X)", f, raw);
        return std::string(buf);
    }
    case DXGI_FORMAT_R11G11B10_FLOAT: {
        uint32_t packed = 0u;
        std::memcpy(&packed, p00, 4u);
        float rgb[3]{};
        DecodeR11G11B10(packed, rgb);
        float avg[3]{};
        for (int k = 0; k < 4; ++k) {
            uint32_t pk = 0u;
            std::memcpy(&pk, pts[k], 4u);
            float rk[3]{};
            DecodeR11G11B10(pk, rk);
            for (int c = 0; c < 3; ++c) avg[c] += rk[c] * 0.25f;
        }
        std::snprintf(
            buf, sizeof(buf),
            "r11g11b10=[%.5f %.5f %.5f] avg2x2=[%.5f %.5f %.5f]",
            rgb[0], rgb[1], rgb[2], avg[0], avg[1], avg[2]
        );
        return std::string(buf);
    }
    case DXGI_FORMAT_R10G10B10A2_UNORM: {
        uint32_t pk = 0u;
        std::memcpy(&pk, p00, 4u);
        const float r = (pk & 0x3FFu) / 1023.0f;
        const float g = ((pk >> 10u) & 0x3FFu) / 1023.0f;
        const float b = ((pk >> 20u) & 0x3FFu) / 1023.0f;
        const float a = ((pk >> 30u) & 0x3u) / 3.0f;
        std::snprintf(buf, sizeof(buf), "r10g10b10a2=[%.4f %.4f %.4f %.2f]", r, g, b, a);
        return std::string(buf);
    }
    default:
        return "unsupported";
    }
}

std::string ExtractDxbcDigestHex(const void* bc, size_t len) {
    if (bc == nullptr || len < 32u) return {};
    const auto* b = static_cast<const uint8_t*>(bc);
    if (b[0] != 0x44u || b[1] != 0x58u || b[2] != 0x42u || b[3] != 0x43u) return {};
    char hex[33]{};
    static constexpr char kH[] = "0123456789ABCDEF";
    for (int i = 0; i < 16; ++i) {
        hex[i * 2]     = kH[(b[4 + i] >> 4u) & 0xFu];
        hex[i * 2 + 1] = kH[b[4 + i] & 0xFu];
    }
    return std::string(hex, 32u);
}

struct DumperSubobjLayout {
    size_t innerOff  = 0u;
    size_t innerSize = 0u;
    size_t stride    = 0u;
};

template <typename T>
constexpr DumperSubobjLayout MakeDumperSubobjLayout() noexcept {
    struct alignas(void*) StreamSubobjProbe {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        T                                   inner;
    };
    return DumperSubobjLayout{
        offsetof(StreamSubobjProbe, inner),
        sizeof(T),
        sizeof(StreamSubobjProbe)
    };
}

DumperSubobjLayout GetDumperSubobjLayout(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE st) noexcept {
    switch (st) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        return MakeDumperSubobjLayout<ID3D12RootSignature*>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    return MakeDumperSubobjLayout<D3D12_SHADER_BYTECODE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         return MakeDumperSubobjLayout<D3D12_STREAM_OUTPUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 return MakeDumperSubobjLayout<D3D12_BLEND_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             return MakeDumperSubobjLayout<UINT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            return MakeDumperSubobjLayout<D3D12_RASTERIZER_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           return MakeDumperSubobjLayout<D3D12_RASTERIZER_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           return MakeDumperSubobjLayout<D3D12_RASTERIZER_DESC2>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         return MakeDumperSubobjLayout<D3D12_DEPTH_STENCIL_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        return MakeDumperSubobjLayout<D3D12_DEPTH_STENCIL_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        return MakeDumperSubobjLayout<D3D12_DEPTH_STENCIL_DESC2>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          return MakeDumperSubobjLayout<D3D12_INPUT_LAYOUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    return MakeDumperSubobjLayout<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    return MakeDumperSubobjLayout<D3D12_PRIMITIVE_TOPOLOGY_TYPE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return MakeDumperSubobjLayout<D3D12_RT_FORMAT_ARRAY>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  return MakeDumperSubobjLayout<DXGI_FORMAT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           return MakeDumperSubobjLayout<DXGI_SAMPLE_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            return MakeDumperSubobjLayout<D3D12_CACHED_PIPELINE_STATE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 return MakeDumperSubobjLayout<D3D12_PIPELINE_STATE_FLAGS>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       return MakeDumperSubobjLayout<D3D12_VIEW_INSTANCING_DESC>();
    default: return {};
    }
}

void CopyDepthStencil1To0(const D3D12_DEPTH_STENCIL_DESC1& src, D3D12_DEPTH_STENCIL_DESC& dst) noexcept {
    dst.DepthEnable      = src.DepthEnable;
    dst.DepthWriteMask   = src.DepthWriteMask;
    dst.DepthFunc        = src.DepthFunc;
    dst.StencilEnable    = src.StencilEnable;
    dst.StencilReadMask  = src.StencilReadMask;
    dst.StencilWriteMask = src.StencilWriteMask;
    dst.FrontFace        = src.FrontFace;
    dst.BackFace         = src.BackFace;
}

void CopyDepthStencil2To0(const D3D12_DEPTH_STENCIL_DESC2& src, D3D12_DEPTH_STENCIL_DESC& dst) noexcept {
    dst.DepthEnable      = src.DepthEnable;
    dst.DepthWriteMask   = src.DepthWriteMask;
    dst.DepthFunc        = src.DepthFunc;
    dst.StencilEnable    = src.StencilEnable;
    dst.StencilReadMask  = src.FrontFace.StencilReadMask;
    dst.StencilWriteMask = src.FrontFace.StencilWriteMask;
    dst.FrontFace.StencilFailOp      = src.FrontFace.StencilFailOp;
    dst.FrontFace.StencilDepthFailOp = src.FrontFace.StencilDepthFailOp;
    dst.FrontFace.StencilPassOp      = src.FrontFace.StencilPassOp;
    dst.FrontFace.StencilFunc        = src.FrontFace.StencilFunc;
    dst.BackFace.StencilFailOp       = src.BackFace.StencilFailOp;
    dst.BackFace.StencilDepthFailOp  = src.BackFace.StencilDepthFailOp;
    dst.BackFace.StencilPassOp       = src.BackFace.StencilPassOp;
    dst.BackFace.StencilFunc         = src.BackFace.StencilFunc;
}

void CopyRast1To0(const D3D12_RASTERIZER_DESC1& src, D3D12_RASTERIZER_DESC& dst) noexcept {
    dst.FillMode              = src.FillMode;
    dst.CullMode              = src.CullMode;
    dst.FrontCounterClockwise = src.FrontCounterClockwise;
    dst.DepthBias             = static_cast<INT>(src.DepthBias);
    dst.DepthBiasClamp        = src.DepthBiasClamp;
    dst.SlopeScaledDepthBias  = src.SlopeScaledDepthBias;
    dst.DepthClipEnable       = src.DepthClipEnable;
    dst.MultisampleEnable     = src.MultisampleEnable;
    dst.AntialiasedLineEnable = src.AntialiasedLineEnable;
    dst.ForcedSampleCount     = src.ForcedSampleCount;
    dst.ConservativeRaster    = src.ConservativeRaster;
}

void CopyRast2To0(const D3D12_RASTERIZER_DESC2& src, D3D12_RASTERIZER_DESC& dst) noexcept {
    dst.FillMode              = src.FillMode;
    dst.CullMode              = src.CullMode;
    dst.FrontCounterClockwise = src.FrontCounterClockwise;
    dst.DepthBias             = static_cast<INT>(src.DepthBias);
    dst.DepthBiasClamp        = src.DepthBiasClamp;
    dst.SlopeScaledDepthBias  = src.SlopeScaledDepthBias;
    dst.DepthClipEnable       = src.DepthClipEnable;
    dst.MultisampleEnable     = FALSE;
    dst.AntialiasedLineEnable = FALSE;
    dst.ForcedSampleCount     = src.ForcedSampleCount;
    dst.ConservativeRaster    = src.ConservativeRaster;
}

} // namespace

RenderDragonDumper& RenderDragonDumper::Instance() noexcept {
    static RenderDragonDumper inst;
    return inst;
}

void RenderDragonDumper::InitializeOnce() noexcept {
    if (mInitialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
#if defined(VIBRANTPT_STANDALONE)
    mDisableLegacyPathEnv = true;
#endif
    if (const char* v = std::getenv("VIBRANTPT_DISABLE_LEGACY_PATH"); v != nullptr && v[0] == '1') {
        mDisableLegacyPathEnv = true;
    }
    if (const char* v = std::getenv("VIBRANTPT_FRONTEND"); v != nullptr && std::strcmp(v, "renderdragon") == 0) {
        mDisableLegacyPathEnv = true;
    }
    if (const char* v = std::getenv("VIBRANTPT_RD_DUMP"); v != nullptr && v[0] == '1') {
        mAutoDumpEnv = true;
    }
    if (const char* v = std::getenv("VIBRANTPT_ENABLE_RD_DUMP_POLL"); v != nullptr && v[0] == '1') {
        mEnableTriggerFilePoll = true;
    }
}

void RenderDragonDumper::Shutdown() noexcept {
    mRecording.store(false, std::memory_order_release);
    mArmedOrRecording.store(false, std::memory_order_release);
    mPendingReadbackFrame = 0u;
    std::lock_guard<std::mutex> lock(mMutex);
    mReadbackBuf.Reset();
    mDevice = nullptr;
    mEvents.clear();
    mProbes.clear();
    mDepthProbes.clear();
    mProbeCountPerRes.clear();
    mDepthProbeCountPerRes.clear();
    mPsoCounters.clear();
    mReferencedInFrame.clear();
}

bool RenderDragonDumper::EnsureReadbackBuffer(ID3D12Device* device) noexcept {
    if (mReadbackBuf != nullptr) return true;
    if (device == nullptr) return false;

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = kReadbackBufBytes;
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.Format           = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    return SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mReadbackBuf)
    ));
}

const char* RenderDragonDumper::DxgiFormatName(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_UNKNOWN:                return "UNKNOWN";
    case DXGI_FORMAT_R8G8B8A8_UNORM:         return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:    return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:         return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM:      return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UINT:       return "R10G10B10A2_UINT";
    case DXGI_FORMAT_R11G11B10_FLOAT:        return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R16G16_FLOAT:           return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:     return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_UNORM:     return "R16G16B16A16_UNORM";
    case DXGI_FORMAT_R16G16B16A16_UINT:      return "R16G16B16A16_UINT";
    case DXGI_FORMAT_R16G16B16A16_SNORM:     return "R16G16B16A16_SNORM";
    case DXGI_FORMAT_R16G16B16A16_SINT:      return "R16G16B16A16_SINT";
    case DXGI_FORMAT_R8G8_UNORM:             return "R8G8_UNORM";
    case DXGI_FORMAT_R8G8_SNORM:             return "R8G8_SNORM";
    case DXGI_FORMAT_R8_UNORM:               return "R8_UNORM";
    case DXGI_FORMAT_R8_UINT:                return "R8_UINT";
    case DXGI_FORMAT_R16_TYPELESS:           return "R16_TYPELESS";
    case DXGI_FORMAT_D16_UNORM:              return "D16_UNORM";
    case DXGI_FORMAT_R16_UNORM:              return "R16_UNORM";
    case DXGI_FORMAT_R16_FLOAT:              return "R16_FLOAT";
    case DXGI_FORMAT_R32_FLOAT:              return "R32_FLOAT";
    case DXGI_FORMAT_D32_FLOAT:              return "D32_FLOAT";
    case DXGI_FORMAT_R32_TYPELESS:           return "R32_TYPELESS";
    case DXGI_FORMAT_D24_UNORM_S8_UINT:      return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_R24G8_TYPELESS:         return "R24G8_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:   return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32G8X24_TYPELESS:      return "R32G8X24_TYPELESS";
    default: {
        static thread_local char buf[24];
        std::snprintf(buf, sizeof(buf), "FMT_%u", static_cast<unsigned>(fmt));
        return buf;
    }
    }
}

void RenderDragonDumper::OnPresent(
    ID3D12Device* device,
    uint32_t      frameIdx,
    uint32_t      swapW,
    uint32_t      swapH,
    DXGI_FORMAT   swapFmt
) noexcept {
    InitializeOnce();

    if (mPendingReadbackFrame != 0u && frameIdx >= mPendingReadbackFrame) {
        mPendingReadbackFrame = 0u;
        FlushLog();
        mArmedOrRecording.store(false, std::memory_order_release);
        return;
    }

    if (mRecording.load(std::memory_order_acquire)) {
        mRecording.store(false, std::memory_order_release);
        mCaptureFrameIdx      = frameIdx;
        mCaptureSwapW         = swapW;
        mCaptureSwapH         = swapH;
        mCaptureSwapFmt       = swapFmt;
        mPendingReadbackFrame = frameIdx + 4u;
        return;
    }

    if (mPendingReadbackFrame != 0u) {
        return;
    }

    bool shouldArm = false;
    if (mManualRequest.exchange(false, std::memory_order_acq_rel)) {
        shouldArm = true;
    } else if (mAutoDumpEnv && !mAutoDumpFired && frameIdx >= 120u) {
        mAutoDumpFired = true;
        shouldArm      = true;
    } else if (mEnableTriggerFilePoll && (frameIdx % 30u) == 0u) {
        std::error_code ec;
        if (std::filesystem::exists(GetTriggerPath(), ec)) {
            std::filesystem::remove(GetTriggerPath(), ec);
            shouldArm = true;
        }
    }

    if (shouldArm) {
        std::lock_guard<std::mutex> lock(mMutex);
        mDevice = device;
        EnsureReadbackBuffer(device);
        mCaptureSwapW   = swapW;
        mCaptureSwapH   = swapH;
        mCaptureSwapFmt = swapFmt;
        mPsoCounters.clear();
        mProbeCountPerRes.clear();
        mDepthProbeCountPerRes.clear();
        mEvents.clear();
        mProbes.clear();
        mDepthProbes.clear();
        mReferencedInFrame.clear();
        mCurPso.clear();
        mCmdSummaries.clear();
        mArmedOrRecording.store(true, std::memory_order_release);
        mRecording.store(true, std::memory_order_release);
    }
}

void RenderDragonDumper::TrackTexture2D(
    ID3D12Resource*            res,
    const D3D12_RESOURCE_DESC& desc,
    D3D12_RESOURCE_STATES      initialState
) noexcept {
    if (res == nullptr || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        return;
    }
    if (desc.Width < 320ull || desc.Height < 180u) {
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mTextures.find(res);
    if (it == mTextures.end() && mTextures.size() >= 4096u) {
        return;
    }
    TrackedTex t{};
    t.ptr          = res;
    t.width        = desc.Width;
    t.height       = desc.Height;
    t.format       = desc.Format;
    t.flags        = desc.Flags;
    t.mipLevels    = desc.MipLevels;
    t.arraySize    = desc.DepthOrArraySize;
    t.initialState = initialState;
    t.seqId        = (it != mTextures.end()) ? it->second.seqId : mNextSeqId++;
    mTextures[res] = t;
}

void RenderDragonDumper::TrackRTV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res, DXGI_FORMAT viewFmt) noexcept {
    if (res == nullptr || handle.ptr == 0u) return;
    std::lock_guard<std::mutex> lock(mMutex);
    mRtvViews[handle.ptr] = ViewInfo{ res, viewFmt };
}

void RenderDragonDumper::TrackDSV(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* res, DXGI_FORMAT viewFmt) noexcept {
    if (res == nullptr || handle.ptr == 0u) return;
    std::lock_guard<std::mutex> lock(mMutex);
    mDsvViews[handle.ptr] = ViewInfo{ res, viewFmt };
}

void RenderDragonDumper::RequestDump() noexcept {
    mManualRequest.store(true, std::memory_order_release);
}

void RenderDragonDumper::TrackGraphicsPso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, ID3D12PipelineState* pso) noexcept {
    if (desc == nullptr || pso == nullptr) return;
    PsoMeta pm{};
    pm.isCompute       = false;
    pm.numRtvs         = std::min<uint32_t>(desc->NumRenderTargets, 8u);
    for (uint32_t i = 0u; i < pm.numRtvs; ++i) pm.rtvFormats[i] = desc->RTVFormats[i];
    pm.dsvFormat       = desc->DSVFormat;
    pm.topology        = desc->PrimitiveTopologyType;
    pm.hasBlend        = true;
    pm.blend           = desc->BlendState;
    pm.hasDepthStencil = true;
    pm.depthStencil    = desc->DepthStencilState;
    pm.hasRasterizer   = true;
    pm.rasterizer      = desc->RasterizerState;
    pm.vsDig           = ExtractDxbcDigestHex(desc->VS.pShaderBytecode, desc->VS.BytecodeLength);
    pm.psDig           = ExtractDxbcDigestHex(desc->PS.pShaderBytecode, desc->PS.BytecodeLength);
    std::lock_guard<std::mutex> lock(mMutex);
    mPsoMeta[pso] = std::move(pm);
}

void RenderDragonDumper::TrackComputePso(const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, ID3D12PipelineState* pso) noexcept {
    if (desc == nullptr || pso == nullptr) return;
    PsoMeta pm{};
    pm.isCompute = true;
    pm.csDig     = ExtractDxbcDigestHex(desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
    std::lock_guard<std::mutex> lock(mMutex);
    mPsoMeta[pso] = std::move(pm);
}

void RenderDragonDumper::TrackPipelineStateStream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, ID3D12PipelineState* pso) noexcept {
    if (desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr || desc->SizeInBytes < 8u || pso == nullptr) return;
    PsoMeta pm{};
    const auto* cur = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
    const auto* end = cur + desc->SizeInBytes;
    while (cur + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE st{};
        std::memcpy(&st, cur, sizeof(st));
        const DumperSubobjLayout lay = GetDumperSubobjLayout(st);
        if (lay.stride == 0u || cur + lay.innerOff + lay.innerSize > end) break;
        const uint8_t* pay = cur + lay.innerOff;
        if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) {
            D3D12_SHADER_BYTECODE sb{};
            std::memcpy(&sb, pay, lay.innerSize);
            pm.vsDig = ExtractDxbcDigestHex(sb.pShaderBytecode, sb.BytecodeLength);
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
            D3D12_SHADER_BYTECODE sb{};
            std::memcpy(&sb, pay, lay.innerSize);
            pm.psDig = ExtractDxbcDigestHex(sb.pShaderBytecode, sb.BytecodeLength);
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) {
            D3D12_SHADER_BYTECODE sb{};
            std::memcpy(&sb, pay, lay.innerSize);
            pm.isCompute = true;
            pm.csDig     = ExtractDxbcDigestHex(sb.pShaderBytecode, sb.BytecodeLength);
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
            D3D12_RT_FORMAT_ARRAY r{};
            std::memcpy(&r, pay, lay.innerSize);
            pm.numRtvs = std::min<uint32_t>(r.NumRenderTargets, 8u);
            for (uint32_t i = 0u; i < pm.numRtvs; ++i) pm.rtvFormats[i] = r.RTFormats[i];
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
            std::memcpy(&pm.dsvFormat, pay, lay.innerSize);
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
            std::memcpy(&pm.topology, pay, lay.innerSize);
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
            std::memcpy(&pm.blend, pay, lay.innerSize);
            pm.hasBlend = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
            std::memcpy(&pm.depthStencil, pay, lay.innerSize);
            pm.hasDepthStencil = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
            D3D12_DEPTH_STENCIL_DESC1 ds1{};
            std::memcpy(&ds1, pay, lay.innerSize);
            CopyDepthStencil1To0(ds1, pm.depthStencil);
            pm.hasDepthStencil = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) {
            D3D12_DEPTH_STENCIL_DESC2 ds2{};
            std::memcpy(&ds2, pay, lay.innerSize);
            CopyDepthStencil2To0(ds2, pm.depthStencil);
            pm.hasDepthStencil = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
            std::memcpy(&pm.rasterizer, pay, lay.innerSize);
            pm.hasRasterizer = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) {
            D3D12_RASTERIZER_DESC1 r1{};
            std::memcpy(&r1, pay, lay.innerSize);
            CopyRast1To0(r1, pm.rasterizer);
            pm.hasRasterizer = true;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) {
            D3D12_RASTERIZER_DESC2 r2{};
            std::memcpy(&r2, pay, lay.innerSize);
            CopyRast2To0(r2, pm.rasterizer);
            pm.hasRasterizer = true;
        }
        cur += lay.stride;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mPsoMeta[pso] = std::move(pm);
}

void RenderDragonDumper::RecordSetPipelineState(ID3D12GraphicsCommandList* cmdList, ID3D12PipelineState* pso) noexcept {
    if (!IsRecording() || cmdList == nullptr) return;
    std::lock_guard<std::mutex> lock(mMutex);
    ++mPsoCounters[cmdList];
    mCurPso[cmdList] = pso;
    if (pso != nullptr) {
        auto& uses = mCmdSummaries[cmdList].psoUses;
        const bool exists = std::any_of(uses.begin(), uses.end(), [&](const PsoUse& u) { return u.pso == pso; });
        if (!exists) {
            uses.push_back(PsoUse{ pso, 0u, 0u, 0u, 0u });
        }
    }
}

void RenderDragonDumper::RecordDraw(ID3D12GraphicsCommandList* cmdList, bool skipped) noexcept {
    if (!IsRecording() || cmdList == nullptr) return;
    std::lock_guard<std::mutex> lock(mMutex);
    auto& cs = mCmdSummaries[cmdList];
    if (skipped) ++cs.skippedDraws; else ++cs.draws;
    ID3D12PipelineState* cur = mCurPso[cmdList];
    auto it = std::find_if(cs.psoUses.begin(), cs.psoUses.end(), [&](const PsoUse& u) { return u.pso == cur; });
    if (it == cs.psoUses.end()) {
        cs.psoUses.push_back(PsoUse{ cur, skipped ? 0u : 1u, skipped ? 1u : 0u, 0u, 0u });
    } else {
        if (skipped) ++it->skippedDraws; else ++it->draws;
    }
}

void RenderDragonDumper::RecordDispatch(ID3D12GraphicsCommandList* cmdList, UINT gx, UINT gy, UINT gz, bool skipped) noexcept {
    if (!IsRecording() || cmdList == nullptr) return;
    std::lock_guard<std::mutex> lock(mMutex);
    auto& cs = mCmdSummaries[cmdList];
    if (skipped) ++cs.skippedDispatches; else ++cs.dispatches;
    ID3D12PipelineState* cur = mCurPso[cmdList];
    auto it = std::find_if(cs.psoUses.begin(), cs.psoUses.end(), [&](const PsoUse& u) { return u.pso == cur; });
    if (it == cs.psoUses.end()) {
        cs.psoUses.push_back(PsoUse{ cur, 0u, 0u, skipped ? 0u : 1u, skipped ? 1u : 0u });
    } else {
        if (skipped) ++it->skippedDispatches; else ++it->dispatches;
    }
    PassEvent ev{};
    ev.kind               = EventKind::Dispatch;
    ev.cmdList            = cmdList;
    ev.psoSince           = mPsoCounters[cmdList];
    mPsoCounters[cmdList] = 0u;
    ev.gx                 = gx;
    ev.gy                 = gy;
    ev.gz                 = gz;
    mEvents.push_back(std::move(ev));
}

void RenderDragonDumper::RecordOMSetRenderTargets(
    ID3D12GraphicsCommandList*         cmdList,
    UINT                               numRTVs,
    const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
    BOOL                               singleRange,
    UINT                               rtvIncSize,
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv
) noexcept {
    if (!IsRecording() || cmdList == nullptr) return;
    std::lock_guard<std::mutex> lock(mMutex);
    PassEvent ev{};
    ev.kind               = EventKind::OmSetRt;
    ev.cmdList            = cmdList;
    ev.psoSince           = mPsoCounters[cmdList];
    mPsoCounters[cmdList] = 0u;
    ev.numRTVs            = (numRTVs < 8u) ? numRTVs : 8u;
    if (rtvs != nullptr) {
        for (UINT i = 0u; i < ev.numRTVs; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = singleRange
                ? D3D12_CPU_DESCRIPTOR_HANDLE{ rtvs[0].ptr + static_cast<SIZE_T>(i) * rtvIncSize }
                : rtvs[i];
            auto it = mRtvViews.find(h.ptr);
            if (it != mRtvViews.end()) {
                ev.rtvs[i].res     = it->second.res;
                ev.rtvs[i].viewFmt = it->second.viewFmt;
                if (it->second.res != nullptr && mTextures.find(it->second.res) != mTextures.end()) {
                    mReferencedInFrame.insert(it->second.res);
                }
            }
        }
    }
    if (dsv != nullptr) {
        auto dit = mDsvViews.find(dsv->ptr);
        if (dit != mDsvViews.end()) {
            ev.dsv.res     = dit->second.res;
            ev.dsv.viewFmt = dit->second.viewFmt;
            if (dit->second.res != nullptr && mTextures.find(dit->second.res) != mTextures.end()) {
                mReferencedInFrame.insert(dit->second.res);
            }
        }
    }
    mEvents.push_back(std::move(ev));
}

void RenderDragonDumper::RecordResourceBarrier(
    ID3D12GraphicsCommandList*    cmdList,
    UINT                          numBarriers,
    const D3D12_RESOURCE_BARRIER* barriers
) noexcept {
    if (!IsRecording() || cmdList == nullptr || barriers == nullptr || numBarriers == 0u) return;
    std::lock_guard<std::mutex> lock(mMutex);
    auto ensureTrackedLocked = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES initHint) -> bool {
        if (res == nullptr) return false;
        if (mTextures.find(res) != mTextures.end()) return true;
        if (mTextures.size() >= 4096u) return false;
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width < 320ull || d.Height < 180u) {
            return false;
        }
        TrackedTex t{};
        t.ptr          = res;
        t.width        = d.Width;
        t.height       = d.Height;
        t.format       = d.Format;
        t.flags        = d.Flags;
        t.mipLevels    = d.MipLevels;
        t.arraySize    = d.DepthOrArraySize;
        t.initialState = initHint;
        t.seqId        = mNextSeqId++;
        mTextures[res] = t;
        return true;
    };

    for (UINT i = 0u; i < numBarriers; ++i) {
        if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            ID3D12Resource* res = barriers[i].Transition.pResource;
            if (!ensureTrackedLocked(res, barriers[i].Transition.StateBefore)) continue;
            mReferencedInFrame.insert(res);
            PassEvent ev{};
            ev.kind        = EventKind::BarrierTransition;
            ev.cmdList     = cmdList;
            ev.barrierRes  = res;
            ev.stateBefore = barriers[i].Transition.StateBefore;
            ev.stateAfter  = barriers[i].Transition.StateAfter;
            mEvents.push_back(std::move(ev));
        } else if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            ID3D12Resource* res = barriers[i].UAV.pResource;
            if (!ensureTrackedLocked(res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) continue;
            mReferencedInFrame.insert(res);
            PassEvent ev{};
            ev.kind       = EventKind::BarrierUav;
            ev.cmdList    = cmdList;
            ev.barrierRes = res;
            mEvents.push_back(std::move(ev));
        }
    }
}

void RenderDragonDumper::OnExecuteCommandLists(
    ID3D12CommandQueue*       queue,
    UINT                      numCmdLists,
    ID3D12CommandList* const* cmdLists
) noexcept {
    if (!IsRecording() || queue == nullptr || cmdLists == nullptr || numCmdLists == 0u) return;
    std::lock_guard<std::mutex> lock(mMutex);
    PassEvent ev{};
    ev.kind  = EventKind::ExecCmdLists;
    ev.queue = queue;
    ev.execCmds.assign(cmdLists, cmdLists + numCmdLists);
    mEvents.push_back(std::move(ev));
}

void RenderDragonDumper::OnPostResourceBarrier(
    ID3D12GraphicsCommandList*    cmdList,
    UINT                          numBarriers,
    const D3D12_RESOURCE_BARRIER* barriers
) noexcept {
    if (!IsRecording() || cmdList == nullptr || barriers == nullptr || numBarriers == 0u) return;
    if (cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;

    struct PendingColorCopy {
        ProbeSlot             slot{};
        UINT                  subres      = 0u;
        UINT                  barrierSub  = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bool                  needBarrier = false;
        D3D12_RESOURCE_STATES restoreSt   = D3D12_RESOURCE_STATE_COMMON;
    };
    struct PendingDepthCopy {
        ID3D12Resource*                    srcRes           = nullptr;
        ID3D12Resource*                    rbBuf            = nullptr;
        UINT                               plane1Subres     = 1u;
        bool                               hasStencil       = false;
        bool                               needBarrier      = false;
        D3D12_RESOURCE_STATES              restoreSt        = D3D12_RESOURCE_STATE_COMMON;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT stencilFootprint{};
    };

    std::vector<PendingColorCopy> colorCopies;
    std::vector<PendingDepthCopy> depthCopies;
    ID3D12Resource* rb = nullptr;

    {
        std::lock_guard<std::mutex> lock(mMutex);
        rb = mReadbackBuf.Get();
        if (rb == nullptr || mCaptureSwapW < 2u || mCaptureSwapH < 2u) {
            return;
        }
        for (UINT i = 0u; i < numBarriers; ++i) {
            if (barriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
            if (barriers[i].Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) continue;
            const auto& tr = barriers[i].Transition;
            if (tr.pResource == nullptr) continue;

            auto it = mTextures.find(tr.pResource);
            if (it == mTextures.end()) {
                const D3D12_RESOURCE_DESC d = tr.pResource->GetDesc();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    d.Width >= 320ull && d.Height >= 180u && mTextures.size() < 4096u) {
                    TrackedTex t{};
                    t.ptr          = tr.pResource;
                    t.width        = d.Width;
                    t.height       = d.Height;
                    t.format       = d.Format;
                    t.flags        = d.Flags;
                    t.mipLevels    = d.MipLevels;
                    t.arraySize    = d.DepthOrArraySize;
                    t.initialState = tr.StateBefore;
                    t.seqId        = mNextSeqId++;
                    it             = mTextures.emplace(tr.pResource, t).first;
                } else {
                    continue;
                }
            }
            const TrackedTex& tex = it->second;
            if (tex.width < 320ull || tex.height < 180u || tex.arraySize != 1u) {
                continue;
            }

            // 1. Depth + S8 Stencil full-subresource probes (opaqueDepth, translucentDepth)
            bool hasStencil = false;
            if (IsSupportedProbeDepthFormat(tex.format, hasStencil)) {
                if (mDepthProbes.size() < kMaxDepthProbes &&
                    mDevice != nullptr &&
                    tr.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
                    (tr.StateBefore & D3D12_RESOURCE_STATE_DEPTH_WRITE) != 0 &&
                    (tr.StateAfter & (D3D12_RESOURCE_STATE_DEPTH_READ |
                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                      D3D12_RESOURCE_STATE_COPY_SOURCE)) != 0) {
                    uint32_t& dcnt = mDepthProbeCountPerRes[tr.pResource];
                    if (dcnt < 3u) {
                        const D3D12_RESOURCE_DESC resDesc = tr.pResource->GetDesc();
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp0{};
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp1{};
                        UINT64 bytes0 = 0ull;
                        UINT64 bytes1 = 0ull;
                        mDevice->GetCopyableFootprints(&resDesc, 0u, 1u, 0ull, &fp0, nullptr, nullptr, &bytes0);
                        const UINT plane1Sub = static_cast<UINT>(resDesc.MipLevels) * static_cast<UINT>(resDesc.DepthOrArraySize);
                        UINT64 totalBytes = bytes0;
                        if (hasStencil && bytes0 > 0ull) {
                            const UINT64 off1 = (bytes0 + 511ull) & ~511ull;
                            mDevice->GetCopyableFootprints(&resDesc, plane1Sub, 1u, off1, &fp1, nullptr, nullptr, &bytes1);
                            if (bytes1 > 0ull) {
                                totalBytes = off1 + bytes1;
                            } else {
                                hasStencil = false;
                            }
                        }
                        if (bytes0 > 0ull && totalBytes > 0ull && totalBytes <= 128ull * 1024ull * 1024ull) {
                            D3D12_HEAP_PROPERTIES hp{};
                            hp.Type = D3D12_HEAP_TYPE_READBACK;
                            D3D12_RESOURCE_DESC rbd{};
                            rbd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
                            rbd.Width            = totalBytes;
                            rbd.Height           = 1u;
                            rbd.DepthOrArraySize = 1u;
                            rbd.MipLevels        = 1u;
                            rbd.Format           = DXGI_FORMAT_UNKNOWN;
                            rbd.SampleDesc.Count = 1u;
                            rbd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                            Microsoft::WRL::ComPtr<ID3D12Resource> drb;
                            if (SUCCEEDED(mDevice->CreateCommittedResource(
                                    &hp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                    nullptr, IID_PPV_ARGS(&drb)))) {
                                ++dcnt;
                                DepthProbeSlot ds{};
                                ds.slotIdx          = static_cast<uint32_t>(mDepthProbes.size());
                                ds.passIdx          = dcnt;
                                ds.res              = tr.pResource;
                                ds.seqId            = tex.seqId;
                                ds.format           = tex.format;
                                ds.width            = static_cast<uint32_t>(tex.width);
                                ds.height           = tex.height;
                                ds.cmdList          = cmdList;
                                ds.stBefore         = tr.StateBefore;
                                ds.stAfter          = tr.StateAfter;
                                ds.hasStencil       = hasStencil;
                                ds.depthFootprint   = fp0;
                                ds.stencilFootprint = fp1;
                                ds.totalBytes       = totalBytes;
                                const uint32_t pw   = ds.width;
                                const uint32_t ph   = ds.height;
                                ds.ptX[0]           = std::min(pw / 2u, pw - 1u);
                                ds.ptY[0]           = std::min(ph / 2u, ph - 1u);
                                ds.ptX[1]           = std::min(pw / 2u, pw - 1u);
                                ds.ptY[1]           = std::min(ph / 12u, ph - 1u);
                                ds.ptX[2]           = std::min(pw / 2u, pw - 1u);
                                ds.ptY[2]           = std::min((ph * 3u) / 4u, ph - 1u);
                                ds.readbackBuf      = drb;

                                PendingDepthCopy pdc{};
                                pdc.srcRes           = tr.pResource;
                                pdc.rbBuf            = drb.Get();
                                pdc.plane1Subres     = plane1Sub;
                                pdc.hasStencil       = hasStencil;
                                pdc.needBarrier      = ((tr.StateAfter & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
                                pdc.restoreSt        = tr.StateAfter;
                                pdc.depthFootprint   = fp0;
                                pdc.stencilFootprint = fp1;

                                mDepthProbes.push_back(std::move(ds));
                                depthCopies.push_back(pdc);
                            }
                        }
                    }
                }
                continue;
            }

            // 2. Color probes (gbuf0/1/2, pre-forward & post-forward deferredHdr)
            if (mProbes.size() >= kMaxProbeSlots) continue;
            if (!IsSupportedProbeColorFormat(tex.format)) continue;

            const bool isRtOut =
                ((tr.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) != 0) &&
                ((tr.StateAfter & (D3D12_RESOURCE_STATE_COPY_SOURCE |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) != 0);
            const bool isHdrPreForward =
                IsHdrFloatProbeFormat(tex.format) &&
                (tr.StateAfter == D3D12_RESOURCE_STATE_RENDER_TARGET) &&
                (tr.StateBefore != D3D12_RESOURCE_STATE_COMMON) &&
                (tr.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET);
            const bool isHdrUavOut =
                IsHdrFloatProbeFormat(tex.format) &&
                (tr.StateBefore == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                ((tr.StateAfter & (D3D12_RESOURCE_STATE_COPY_SOURCE |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_RENDER_TARGET)) != 0);

            if (!isRtOut && !isHdrPreForward && !isHdrUavOut) {
                continue;
            }
            // For multi-mip textures, only probe mip 0 / ALL_SUBRESOURCES
            if (tr.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && tr.Subresource != 0u) {
                continue;
            }
            uint32_t& cnt = mProbeCountPerRes[tr.pResource];
            if (cnt >= 6u) {
                continue;
            }
            ++cnt;

            ProbeSlot slot{};
            slot.slotIdx  = static_cast<uint32_t>(mProbes.size());
            slot.passIdx  = cnt;
            slot.res      = tr.pResource;
            slot.seqId    = tex.seqId;
            slot.format   = tex.format;
            slot.width    = static_cast<uint32_t>(tex.width);
            slot.height   = tex.height;
            slot.cmdList  = cmdList;
            slot.stBefore = tr.StateBefore;
            slot.stAfter  = tr.StateAfter;
            const uint32_t pw = slot.width;
            const uint32_t ph = slot.height;
            slot.ptX[0] = std::min(pw / 2u, pw - 2u);
            slot.ptY[0] = std::min(ph / 2u, ph - 2u);
            slot.ptX[1] = std::min(pw / 2u, pw - 2u);
            slot.ptY[1] = std::min(ph / 12u, ph - 2u);
            slot.ptX[2] = std::min(pw / 2u, pw - 2u);
            slot.ptY[2] = std::min((ph * 3u) / 4u, ph - 2u);

            mProbes.push_back(slot);
            PendingColorCopy pc{};
            pc.slot        = slot;
            pc.subres      = (tr.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ? 0u : tr.Subresource;
            pc.barrierSub  = tr.Subresource;
            pc.needBarrier = ((tr.StateAfter & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
            pc.restoreSt   = tr.StateAfter;
            colorCopies.push_back(pc);
        }
    }

    for (const PendingColorCopy& pc : colorCopies) {
        const ProbeSlot& s = pc.slot;
        if (pc.needBarrier) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = s.res;
            b.Transition.Subresource = pc.barrierSub;
            b.Transition.StateBefore = pc.restoreSt;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cmdList->ResourceBarrier(1u, &b);
        }
        for (UINT pt = 0u; pt < 3u; ++pt) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource                          = rb;
            dst.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Offset             = (static_cast<UINT64>(s.slotIdx) * 3ull + pt) * 1024ull;
            dst.PlacedFootprint.Footprint.Format   = s.format;
            dst.PlacedFootprint.Footprint.Width    = 2u;
            dst.PlacedFootprint.Footprint.Height   = 2u;
            dst.PlacedFootprint.Footprint.Depth    = 1u;
            dst.PlacedFootprint.Footprint.RowPitch = 256u;

            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource        = s.res;
            src.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = pc.subres;

            D3D12_BOX box{ s.ptX[pt], s.ptY[pt], 0u, s.ptX[pt] + 2u, s.ptY[pt] + 2u, 1u };
            cmdList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, &box);
        }
        if (pc.needBarrier) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = s.res;
            b.Transition.Subresource = pc.barrierSub;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter  = pc.restoreSt;
            cmdList->ResourceBarrier(1u, &b);
        }
    }

    for (const PendingDepthCopy& pdc : depthCopies) {
        if (pdc.needBarrier) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = pdc.srcRes;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = pdc.restoreSt;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cmdList->ResourceBarrier(1u, &b);
        }
        {
            D3D12_TEXTURE_COPY_LOCATION dst0{};
            dst0.pResource       = pdc.rbBuf;
            dst0.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst0.PlacedFootprint = pdc.depthFootprint;

            D3D12_TEXTURE_COPY_LOCATION src0{};
            src0.pResource        = pdc.srcRes;
            src0.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src0.SubresourceIndex = 0u;

            cmdList->CopyTextureRegion(&dst0, 0u, 0u, 0u, &src0, nullptr);
        }
        if (pdc.hasStencil) {
            D3D12_TEXTURE_COPY_LOCATION dst1{};
            dst1.pResource       = pdc.rbBuf;
            dst1.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst1.PlacedFootprint = pdc.stencilFootprint;

            D3D12_TEXTURE_COPY_LOCATION src1{};
            src1.pResource        = pdc.srcRes;
            src1.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src1.SubresourceIndex = pdc.plane1Subres;

            cmdList->CopyTextureRegion(&dst1, 0u, 0u, 0u, &src1, nullptr);
        }
        if (pdc.needBarrier) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = pdc.srcRes;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter  = pdc.restoreSt;
            cmdList->ResourceBarrier(1u, &b);
        }
    }
}

void RenderDragonDumper::FlushLog() noexcept {
    std::vector<PassEvent>                               events;
    std::vector<ProbeSlot>                               probes;
    std::vector<DepthProbeSlot>                          depthProbes;
    std::vector<TrackedTex>                              refTextures;
    std::unordered_map<ID3D12Resource*, TrackedTex>      texSnapshot;
    std::unordered_map<ID3D12PipelineState*, PsoMeta>    psoSnap;
    std::unordered_map<ID3D12GraphicsCommandList*, CmdSummary> cmdSnap;
    size_t                                               totalTracked = 0u;
    Microsoft::WRL::ComPtr<ID3D12Resource>               rb;

    {
        std::lock_guard<std::mutex> lock(mMutex);
        events.swap(mEvents);
        probes.swap(mProbes);
        depthProbes.swap(mDepthProbes);
        totalTracked = mTextures.size();
        texSnapshot  = mTextures;
        psoSnap      = mPsoMeta;
        cmdSnap      = mCmdSummaries;
        rb           = mReadbackBuf;
        for (ID3D12Resource* r : mReferencedInFrame) {
            auto it = mTextures.find(r);
            if (it != mTextures.end()) {
                refTextures.push_back(it->second);
            }
        }
        mReferencedInFrame.clear();
        mProbeCountPerRes.clear();
        mDepthProbeCountPerRes.clear();
        mPsoCounters.clear();
        mCmdSummaries.clear();
        mCurPso.clear();
    }

    std::ostringstream out;
    out << "=== VibrantPT RenderDragon D3D12 Frame Dump (Forensic Phase 0) ===\n";
    out << "Swapchain: " << mCaptureSwapW << "x" << mCaptureSwapH << " " << DxgiFormatName(mCaptureSwapFmt)
        << " | FrameIndex: " << mCaptureFrameIdx
        << " | TrackedTex2D(>=320x180): " << totalTracked
        << " | ReferencedTex: " << refTextures.size()
        << " | Events: " << events.size()
        << " | ColorProbes: " << probes.size()
        << " | DepthStencilProbes: " << depthProbes.size() << "\n\n";

    out << "[REFERENCED_TEXTURES]\n";
    for (const TrackedTex& t : refTextures) {
        std::string flagsStr;
        if (t.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) flagsStr += "RT|";
        if (t.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) flagsStr += "DS|";
        if (t.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) flagsStr += "UAV|";
        if (!flagsStr.empty()) flagsStr.pop_back();
        else flagsStr = "NONE";

        const std::string dbgName = QueryDebugName(t.ptr);
        out << "RES#" << t.seqId
            << " ptr=" << static_cast<void*>(t.ptr)
            << " " << t.width << "x" << t.height
            << " fmt=" << DxgiFormatName(t.format)
            << " flags=" << flagsStr
            << " mips=" << t.mipLevels
            << " arr=" << t.arraySize
            << " init=" << FormatResourceState(t.initialState);
        if (!dbgName.empty()) {
            out << " name=\"" << dbgName << "\"";
        }
        out << "\n";
    }

    // Index all retail *.material.bin DXBC digests (recursive, uncapped names)
    std::unordered_map<std::string, std::string> digToMat;
    {
        wchar_t exePathW[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
        std::filesystem::path matDir = std::filesystem::path(exePathW).parent_path() / L"data" / L"renderer" / L"materials";
        std::error_code ec;
        if (!std::filesystem::exists(matDir, ec)) matDir = L"C:\\XboxGames\\Minecraft for Windows\\Content\\data\\renderer\\materials";
        if (std::filesystem::exists(matDir, ec)) {
            for (const auto& ent : std::filesystem::recursive_directory_iterator(matDir, ec)) {
                if (!ent.is_regular_file()) continue;
                const std::string fn = ent.path().filename().string();
                if (fn.size() <= 13u || fn.substr(fn.size() - 13u) != ".material.bin") continue;
                const std::string mname = fn.substr(0u, fn.size() - 13u);
                std::ifstream mf(ent.path(), std::ios::binary);
                if (!mf.is_open()) continue;
                std::vector<uint8_t> buf((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
                for (size_t o = 0u; o + 32u <= buf.size(); ++o) {
                    if (buf[o] == 0x44u && buf[o + 1] == 0x58u && buf[o + 2] == 0x42u && buf[o + 3] == 0x43u) {
                        uint32_t sz = 0u;
                        std::memcpy(&sz, buf.data() + o + 24u, 4u);
                        if (sz >= 64u && o + sz <= buf.size()) {
                            std::string d = ExtractDxbcDigestHex(buf.data() + o, sz);
                            auto it = digToMat.find(d);
                            if (it == digToMat.end()) {
                                digToMat.emplace(std::move(d), mname);
                            } else if (it->second.find(mname) == std::string::npos && it->second.size() < 240u) {
                                it->second += "|";
                                it->second += mname;
                            }
                            o += sz - 1u;
                        }
                    }
                }
            }
        }
    }

    auto lookupDig = [&](const std::string& d) -> std::string {
        if (d.empty()) return {};
        auto it = digToMat.find(d);
        return (it != digToMat.end()) ? it->second : std::string();
    };

    auto shortNameOfPso = [&](ID3D12PipelineState* p) -> std::string {
        if (p == nullptr) return "null";
        auto pit = psoSnap.find(p);
        if (pit == psoSnap.end()) return "untracked";
        const auto& pm = pit->second;
        if (pm.isCompute) {
            std::string n = lookupDig(pm.csDig);
            return n.empty() ? ("CS:" + pm.csDig) : ("CS:" + n);
        }
        std::string np = lookupDig(pm.psDig);
        if (!np.empty()) return np;
        std::string nv = lookupDig(pm.vsDig);
        if (!nv.empty()) return "VS:" + nv;
        return "GFX:ps=" + pm.psDig + ",vs=" + pm.vsDig;
    };

    // Assign stable PSO# indices for every PSO used in executed command lists + aggregate draw/dispatch totals
    struct PsoAgg {
        uint32_t             id                = 0u;
        ID3D12PipelineState* pso               = nullptr;
        uint32_t             draws             = 0u;
        uint32_t             skippedDraws      = 0u;
        uint32_t             dispatches        = 0u;
        uint32_t             skippedDispatches = 0u;
    };
    std::vector<PsoAgg>                                psoList;
    std::unordered_map<ID3D12PipelineState*, uint32_t> psoToId;

    auto getOrAddPsoId = [&](ID3D12PipelineState* p) -> uint32_t {
        auto it = psoToId.find(p);
        if (it != psoToId.end()) return it->second;
        const uint32_t id = static_cast<uint32_t>(psoList.size());
        psoToId.emplace(p, id);
        psoList.push_back(PsoAgg{ id, p, 0u, 0u, 0u, 0u });
        return id;
    };

    for (const PassEvent& ev : events) {
        if (ev.kind != EventKind::ExecCmdLists) continue;
        for (ID3D12CommandList* rawCl : ev.execCmds) {
            auto* cl  = reinterpret_cast<ID3D12GraphicsCommandList*>(rawCl);
            auto  cit = cmdSnap.find(cl);
            if (cit == cmdSnap.end()) continue;
            for (const PsoUse& u : cit->second.psoUses) {
                const uint32_t id = getOrAddPsoId(u.pso);
                psoList[id].draws             += u.draws;
                psoList[id].skippedDraws      += u.skippedDraws;
                psoList[id].dispatches        += u.dispatches;
                psoList[id].skippedDispatches += u.skippedDispatches;
            }
        }
    }

    out << "\n[SUBMISSION_ORDER_PASS_TABLE] (indexedDigests=" << digToMat.size()
        << " trackedPsos=" << psoSnap.size()
        << " usedPsos=" << psoList.size() << ")\n";
    for (const PassEvent& ev : events) {
        if (ev.kind != EventKind::ExecCmdLists) continue;
        for (size_t i = 0u; i < ev.execCmds.size(); ++i) {
            auto* cl  = reinterpret_cast<ID3D12GraphicsCommandList*>(ev.execCmds[i]);
            auto  cit = cmdSnap.find(cl);
            out << "  CMD[" << i << "] " << static_cast<void*>(cl);
            if (cit != cmdSnap.end()) {
                out << " draws=" << cit->second.draws << "(skip=" << cit->second.skippedDraws << ")"
                    << " disp=" << cit->second.dispatches << "(skip=" << cit->second.skippedDispatches << ") psos=[";
                for (size_t pi = 0u; pi < cit->second.psoUses.size(); ++pi) {
                    if (pi > 0u) out << ", ";
                    const PsoUse& u  = cit->second.psoUses[pi];
                    const uint32_t id = getOrAddPsoId(u.pso);
                    out << "PSO#" << id << ":" << shortNameOfPso(u.pso) << "(";
                    if (u.draws > 0u || u.skippedDraws > 0u) {
                        out << "d=" << u.draws;
                        if (u.skippedDraws > 0u) out << "/sk=" << u.skippedDraws;
                    }
                    if (u.dispatches > 0u || u.skippedDispatches > 0u) {
                        if (u.draws > 0u || u.skippedDraws > 0u) out << ",";
                        out << "c=" << u.dispatches;
                        if (u.skippedDispatches > 0u) out << "/sk=" << u.skippedDispatches;
                    }
                    out << ")";
                }
                out << "]";
            } else {
                out << " (no draws/dispatches)";
            }
            out << "\n";
        }
    }

    out << "\n[PSO_DETAILS] (count=" << psoList.size() << ")\n";
    for (const PsoAgg& pa : psoList) {
        out << "PSO#" << pa.id << " ptr=" << static_cast<void*>(pa.pso)
            << " totalDraws=" << pa.draws << "(skip=" << pa.skippedDraws << ")"
            << " totalDisp=" << pa.dispatches << "(skip=" << pa.skippedDispatches << ")";
        auto pit = psoSnap.find(pa.pso);
        if (pit == psoSnap.end()) {
            out << " [UNTRACKED]\n";
            continue;
        }
        const PsoMeta& pm = pit->second;
        if (pm.isCompute) {
            const std::string cm = lookupDig(pm.csDig);
            out << " COMPUTE mat=" << (cm.empty() ? "UNKNOWN" : cm)
                << " csDig=" << (pm.csDig.empty() ? "none" : pm.csDig) << "\n";
            continue;
        }
        const std::string vm = lookupDig(pm.vsDig);
        const std::string pmStr = lookupDig(pm.psDig);
        out << " GFX topo=" << TopologyName(pm.topology)
            << " matPS=" << (pmStr.empty() ? "UNKNOWN" : pmStr)
            << " matVS=" << (vm.empty() ? "UNKNOWN" : vm)
            << "\n  digests: vs=" << (pm.vsDig.empty() ? "none" : pm.vsDig)
            << " ps=" << (pm.psDig.empty() ? "none" : pm.psDig)
            << "\n  formats: RTVs(" << pm.numRtvs << ")=[";
        for (uint32_t r = 0u; r < pm.numRtvs; ++r) {
            if (r > 0u) out << ", ";
            out << DxgiFormatName(pm.rtvFormats[r]);
        }
        out << "] DSV=" << DxgiFormatName(pm.dsvFormat);
        if (pm.hasBlend) {
            const auto& b   = pm.blend;
            const auto& rt0 = b.RenderTarget[0];
            out << "\n  blend: a2c=" << (b.AlphaToCoverageEnable ? 1 : 0)
                << " ind=" << (b.IndependentBlendEnable ? 1 : 0)
                << " RT0(en=" << (rt0.BlendEnable ? 1 : 0)
                << " src=" << BlendName(rt0.SrcBlend)
                << " dst=" << BlendName(rt0.DestBlend)
                << " op=" << BlendOpName(rt0.BlendOp)
                << " srcA=" << BlendName(rt0.SrcBlendAlpha)
                << " dstA=" << BlendName(rt0.DestBlendAlpha)
                << " opA=" << BlendOpName(rt0.BlendOpAlpha)
                << " mask=0x" << std::hex << static_cast<unsigned>(rt0.RenderTargetWriteMask) << std::dec << ")";
            if (b.IndependentBlendEnable && pm.numRtvs > 1u) {
                for (uint32_t r = 1u; r < pm.numRtvs; ++r) {
                    const auto& rtr = b.RenderTarget[r];
                    out << " RT" << r << "(en=" << (rtr.BlendEnable ? 1 : 0)
                        << " src=" << BlendName(rtr.SrcBlend)
                        << " dst=" << BlendName(rtr.DestBlend)
                        << " mask=0x" << std::hex << static_cast<unsigned>(rtr.RenderTargetWriteMask) << std::dec << ")";
                }
            }
        }
        if (pm.hasDepthStencil) {
            const auto& ds = pm.depthStencil;
            out << "\n  depthStencil: depthEn=" << (ds.DepthEnable ? 1 : 0)
                << " write=" << (ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL ? "ALL" : "ZERO")
                << " func=" << CompFuncName(ds.DepthFunc)
                << " stencilEn=" << (ds.StencilEnable ? 1 : 0)
                << " rMask=0x" << std::hex << static_cast<unsigned>(ds.StencilReadMask)
                << " wMask=0x" << static_cast<unsigned>(ds.StencilWriteMask) << std::dec
                << " front=(" << StencilOpName(ds.FrontFace.StencilFailOp) << "/"
                << StencilOpName(ds.FrontFace.StencilDepthFailOp) << "/"
                << StencilOpName(ds.FrontFace.StencilPassOp) << "/"
                << CompFuncName(ds.FrontFace.StencilFunc) << ")"
                << " back=(" << StencilOpName(ds.BackFace.StencilFailOp) << "/"
                << StencilOpName(ds.BackFace.StencilDepthFailOp) << "/"
                << StencilOpName(ds.BackFace.StencilPassOp) << "/"
                << CompFuncName(ds.BackFace.StencilFunc) << ")";
        }
        if (pm.hasRasterizer) {
            const auto& rs = pm.rasterizer;
            out << "\n  rast: fill=" << FillModeName(rs.FillMode)
                << " cull=" << CullModeName(rs.CullMode)
                << " ccw=" << (rs.FrontCounterClockwise ? 1 : 0)
                << " bias=" << rs.DepthBias
                << " slope=" << rs.SlopeScaledDepthBias
                << " clip=" << (rs.DepthClipEnable ? 1 : 0);
        }
        out << "\n";
    }

    out << "\n[FRAME_PASS_LOG]\n";
    auto labelOf = [&](ID3D12Resource* r) -> std::string {
        if (r == nullptr) return "null";
        auto it = texSnapshot.find(r);
        if (it == texSnapshot.end()) {
            char b[32]{};
            std::snprintf(b, sizeof(b), "RES(%p)", static_cast<void*>(r));
            return std::string(b);
        }
        char b[96]{};
        std::snprintf(
            b, sizeof(b), "RES#%u (%llux%u %s)",
            it->second.seqId,
            static_cast<unsigned long long>(it->second.width),
            it->second.height,
            DxgiFormatName(it->second.format)
        );
        return std::string(b);
    };

    for (const PassEvent& ev : events) {
        switch (ev.kind) {
        case EventKind::OmSetRt: {
            out << "OM_SET_RT(cmd=" << static_cast<void*>(ev.cmdList)
                << ", psoSinceLast=" << ev.psoSince
                << ", numRTVs=" << ev.numRTVs << ", RTVs=[";
            for (UINT i = 0u; i < ev.numRTVs; ++i) {
                if (i > 0u) out << ", ";
                out << labelOf(ev.rtvs[i].res);
                if (ev.rtvs[i].viewFmt != DXGI_FORMAT_UNKNOWN) {
                    out << " view=" << DxgiFormatName(ev.rtvs[i].viewFmt);
                }
            }
            out << "], DSV=";
            if (ev.dsv.res != nullptr) {
                out << labelOf(ev.dsv.res);
                if (ev.dsv.viewFmt != DXGI_FORMAT_UNKNOWN) {
                    out << " view=" << DxgiFormatName(ev.dsv.viewFmt);
                }
            } else {
                out << "none";
            }
            out << ")\n";
            break;
        }
        case EventKind::Dispatch: {
            out << "DISPATCH(cmd=" << static_cast<void*>(ev.cmdList)
                << ", psoSinceLast=" << ev.psoSince
                << ", gx=" << ev.gx << ", gy=" << ev.gy << ", gz=" << ev.gz << ")\n";
            break;
        }
        case EventKind::BarrierTransition: {
            out << "BARRIER_TRANSITION(cmd=" << static_cast<void*>(ev.cmdList)
                << ", " << labelOf(ev.barrierRes)
                << ", " << FormatResourceState(ev.stateBefore)
                << " -> " << FormatResourceState(ev.stateAfter) << ")\n";
            break;
        }
        case EventKind::BarrierUav: {
            out << "BARRIER_UAV(cmd=" << static_cast<void*>(ev.cmdList)
                << ", " << labelOf(ev.barrierRes) << ")\n";
            break;
        }
        case EventKind::ExecCmdLists: {
            out << "EXEC_CMD_LISTS(queue=" << static_cast<void*>(ev.queue)
                << ", count=" << ev.execCmds.size() << ", cmds=[";
            for (size_t i = 0u; i < ev.execCmds.size(); ++i) {
                if (i > 0u) out << ", ";
                out << static_cast<void*>(ev.execCmds[i]);
            }
            out << "])\n";
            break;
        }
        }
    }

    out << "\n[PIXEL_PROBES]\n";
    static constexpr const char* kPtNames[3] = { "P0_CENTER", "P1_SKY", "P2_GROUND" };
    if (rb != nullptr && !probes.empty()) {
        void* mapped = nullptr;
        D3D12_RANGE readRange{ 0u, kReadbackBufBytes };
        if (SUCCEEDED(rb->Map(0u, &readRange, &mapped)) && mapped != nullptr) {
            const auto* base = static_cast<const uint8_t*>(mapped);
            for (const ProbeSlot& s : probes) {
                out << "PROBE#" << s.slotIdx
                    << " RES#" << s.seqId
                    << " (" << s.width << "x" << s.height << " " << DxgiFormatName(s.format) << ")"
                    << " pass=" << s.passIdx
                    << " edge=" << FormatResourceState(s.stBefore) << "->" << FormatResourceState(s.stAfter)
                    << " cmd=" << static_cast<void*>(s.cmdList) << "\n";
                for (uint32_t pt = 0u; pt < 3u; ++pt) {
                    const uint64_t off = (static_cast<uint64_t>(s.slotIdx) * 3ull + pt) * 1024ull;
                    out << "  " << kPtNames[pt] << " (" << s.ptX[pt] << "," << s.ptY[pt] << "): "
                        << DecodeProbePoint(s.format, base + off) << "\n";
                }
            }
            D3D12_RANGE emptyRange{ 0u, 0u };
            rb->Unmap(0u, &emptyRange);
        } else {
            out << "(Color probe Map failed)\n";
        }
    } else {
        out << "(No color probes captured)\n";
    }

    out << "\n[DEPTH_STENCIL_PROBES]\n";
    if (!depthProbes.empty()) {
        for (DepthProbeSlot& ds : depthProbes) {
            out << "DEPTH_PROBE#" << ds.slotIdx
                << " RES#" << ds.seqId
                << " (" << ds.width << "x" << ds.height << " " << DxgiFormatName(ds.format) << ")"
                << " pass=" << ds.passIdx
                << " edge=" << FormatResourceState(ds.stBefore) << "->" << FormatResourceState(ds.stAfter)
                << " hasStencil=" << (ds.hasStencil ? 1 : 0)
                << " cmd=" << static_cast<void*>(ds.cmdList) << "\n";
            if (!ds.readbackBuf) {
                out << "  (no readback buffer)\n";
                continue;
            }
            void* mapped = nullptr;
            D3D12_RANGE rr{ 0u, static_cast<SIZE_T>(ds.totalBytes) };
            if (SUCCEEDED(ds.readbackBuf->Map(0u, &rr, &mapped)) && mapped != nullptr) {
                const auto* base = static_cast<const uint8_t*>(mapped);
                const bool isD24 = (ds.format == DXGI_FORMAT_R24G8_TYPELESS || ds.format == DXGI_FORMAT_D24_UNORM_S8_UINT);
                for (uint32_t pt = 0u; pt < 3u; ++pt) {
                    const uint32_t x = ds.ptX[pt];
                    const uint32_t y = ds.ptY[pt];
                    const uint64_t dOff = ds.depthFootprint.Offset +
                                          static_cast<uint64_t>(y) * ds.depthFootprint.Footprint.RowPitch +
                                          static_cast<uint64_t>(x) * 4ull;
                    uint32_t rawD = 0u;
                    float    valD = 0.0f;
                    if (dOff + 4ull <= ds.totalBytes) {
                        std::memcpy(&rawD, base + dOff, 4u);
                        if (isD24) {
                            valD = static_cast<float>(rawD & 0x00FFFFFFu) / 16777215.0f;
                        } else {
                            std::memcpy(&valD, &rawD, 4u);
                        }
                    }
                    char lineBuf[256]{};
                    if (ds.hasStencil) {
                        const uint64_t sOff = ds.stencilFootprint.Offset +
                                              static_cast<uint64_t>(y) * ds.stencilFootprint.Footprint.RowPitch +
                                              static_cast<uint64_t>(x);
                        const uint8_t s8 = (sOff < ds.totalBytes) ? base[sOff] : 0u;
                        std::snprintf(
                            lineBuf, sizeof(lineBuf),
                            "  %s (%u,%u): depth=%.7f (raw=0x%08X) S8=%u (0x%02X)\n",
                            kPtNames[pt], x, y, valD, rawD, static_cast<unsigned>(s8), static_cast<unsigned>(s8)
                        );
                    } else {
                        std::snprintf(
                            lineBuf, sizeof(lineBuf),
                            "  %s (%u,%u): depth=%.7f (raw=0x%08X)\n",
                            kPtNames[pt], x, y, valD, rawD
                        );
                    }
                    out << lineBuf;
                }
                if (ds.hasStencil) {
                    std::array<uint64_t, 256> hist{};
                    const uint32_t rowPitch = ds.stencilFootprint.Footprint.RowPitch;
                    const uint64_t sBase    = ds.stencilFootprint.Offset;
                    if (sBase + static_cast<uint64_t>(ds.height) * rowPitch <= ds.totalBytes) {
                        for (uint32_t y = 0u; y < ds.height; ++y) {
                            const uint8_t* row = base + sBase + static_cast<uint64_t>(y) * rowPitch;
                            for (uint32_t x = 0u; x < ds.width; ++x) {
                                ++hist[row[x]];
                            }
                        }
                        out << "  S8_HISTOGRAM:";
                        uint32_t nonZeroBins = 0u;
                        for (uint32_t v = 0u; v < 256u; ++v) {
                            if (hist[v] > 0ull) {
                                out << " [0x" << std::hex << v << std::dec << "=" << hist[v] << "]";
                                if (v != 0u) ++nonZeroBins;
                            }
                        }
                        out << " (nonZeroDistinct=" << nonZeroBins << ")\n";
                    }
                }
                D3D12_RANGE emptyRange{ 0u, 0u };
                ds.readbackBuf->Unmap(0u, &emptyRange);
            } else {
                out << "  (Depth probe Map failed)\n";
            }
            ds.readbackBuf.Reset();
        }
    } else {
        out << "(No depth/stencil probes captured)\n";
    }

    const std::string text = out.str();
    {
        std::ofstream fLatest(GetDumpLogPath(), std::ios::out | std::ios::trunc);
        if (fLatest.is_open()) {
            fLatest << text;
            fLatest.flush();
        }
    }
    {
        std::ofstream fStamped(GetStampedDumpLogPath(mCaptureFrameIdx), std::ios::out | std::ios::trunc);
        if (fStamped.is_open()) {
            fStamped << text;
            fStamped.flush();
        }
    }
}

} // namespace vibrantpt::hook
