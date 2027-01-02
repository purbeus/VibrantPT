#include "dxr/DxilReflector.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace vibrantpt::dxr {
namespace {

class BitReader {
public:
    BitReader(const uint8_t* data, size_t sizeBytes) noexcept
        : mData(data), mSizeBytes(sizeBytes), mTotalBits(sizeBytes * 8u) {}

    [[nodiscard]] bool AtEnd() const noexcept { return mBitPos >= mTotalBits; }
    [[nodiscard]] size_t BitPos() const noexcept { return mBitPos; }
    void SeekBit(size_t bit) noexcept { mBitPos = (bit <= mTotalBits) ? bit : mTotalBits; }

    uint64_t Read(uint32_t bits) noexcept {
        if (bits == 0u || bits > 64u) return 0ull;
        uint64_t val   = 0ull;
        uint32_t shift = 0u;
        while (bits > 0u) {
            const size_t byteIdx = mBitPos >> 3u;
            const uint32_t bitOff = static_cast<uint32_t>(mBitPos & 7u);
            const uint32_t take   = std::min<uint32_t>(bits, 8u - bitOff);
            if (byteIdx < mSizeBytes) {
                const uint64_t b = (static_cast<uint64_t>(mData[byteIdx]) >> bitOff) & ((1ull << take) - 1ull);
                val |= (b << shift);
            }
            mBitPos += take;
            shift   += take;
            bits    -= take;
        }
        return val;
    }

    uint64_t ReadVbr(uint32_t width) noexcept {
        if (width < 2u || width > 32u) return 0ull;
        uint64_t val   = 0ull;
        uint32_t shift = 0u;
        const uint64_t payloadMask = (1ull << (width - 1u)) - 1ull;
        const uint64_t contBit     = 1ull << (width - 1u);
        for (uint32_t guard = 0u; guard < 16u; ++guard) {
            const uint64_t chunk = Read(width);
            if (shift < 64u) {
                val |= (chunk & payloadMask) << shift;
            }
            if ((chunk & contBit) == 0ull) {
                return val;
            }
            shift += (width - 1u);
        }
        return val;
    }

    void Align32() noexcept {
        const size_t rem = mBitPos & 31u;
        if (rem != 0u) {
            mBitPos = std::min(mTotalBits, mBitPos + (32u - rem));
        }
    }

    void SkipBlob(uint64_t byteLen) noexcept {
        Align32();
        const size_t addBits = static_cast<size_t>(std::min<uint64_t>(byteLen, mSizeBytes)) * 8u;
        mBitPos = std::min(mTotalBits, mBitPos + addBits);
        Align32();
    }

private:
    const uint8_t* mData      = nullptr;
    size_t         mSizeBytes = 0u;
    size_t         mTotalBits = 0u;
    size_t         mBitPos    = 0u;
};

enum class AbbrevKind : uint8_t {
    Literal = 0,
    Fixed   = 1,
    Vbr     = 2,
    Array   = 3,
    Char6   = 4,
    Blob    = 5,
};

struct AbbrevOp {
    AbbrevKind kind      = AbbrevKind::Literal;
    uint64_t   arg       = 0ull;
    AbbrevKind elemKind  = AbbrevKind::Literal;
    uint64_t   elemArg   = 0ull;
};

using AbbrevDef = std::vector<AbbrevOp>;

inline uint64_t DecodeChar6(uint64_t v) noexcept {
    static constexpr char kChar6[65] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    return static_cast<uint64_t>(static_cast<uint8_t>(kChar6[v & 63u]));
}

uint64_t DecodeScalarOp(BitReader& br, AbbrevKind kind, uint64_t arg) noexcept {
    switch (kind) {
    case AbbrevKind::Literal: return arg;
    case AbbrevKind::Fixed:   return br.Read(static_cast<uint32_t>(arg));
    case AbbrevKind::Vbr:     return br.ReadVbr(static_cast<uint32_t>(arg));
    case AbbrevKind::Char6:   return DecodeChar6(br.Read(6u));
    default:                  return 0ull;
    }
}

bool ReadAbbrevDef(BitReader& br, AbbrevDef& out) noexcept {
    out.clear();
    const uint64_t numOps = br.ReadVbr(5u);
    if (numOps == 0ull || numOps > 64ull) return false;
    out.reserve(static_cast<size_t>(numOps));
    for (uint64_t i = 0ull; i < numOps; ++i) {
        AbbrevOp op{};
        const uint64_t isLit = br.Read(1u);
        if (isLit != 0ull) {
            op.kind = AbbrevKind::Literal;
            op.arg  = br.ReadVbr(8u);
        } else {
            const uint64_t enc = br.Read(3u);
            if (enc == 1ull) {
                op.kind = AbbrevKind::Fixed;
                op.arg  = br.ReadVbr(5u);
            } else if (enc == 2ull) {
                op.kind = AbbrevKind::Vbr;
                op.arg  = br.ReadVbr(5u);
            } else if (enc == 3ull) {
                op.kind = AbbrevKind::Array;
                if (++i >= numOps) return false;
                const uint64_t isLit2 = br.Read(1u);
                if (isLit2 != 0ull) {
                    op.elemKind = AbbrevKind::Literal;
                    op.elemArg  = br.ReadVbr(8u);
                } else {
                    const uint64_t e2 = br.Read(3u);
                    if (e2 == 1ull)      { op.elemKind = AbbrevKind::Fixed; op.elemArg = br.ReadVbr(5u); }
                    else if (e2 == 2ull) { op.elemKind = AbbrevKind::Vbr;   op.elemArg = br.ReadVbr(5u); }
                    else if (e2 == 4ull) { op.elemKind = AbbrevKind::Char6; op.elemArg = 6u; }
                    else                 { op.elemKind = AbbrevKind::Fixed; op.elemArg = 0u; }
                }
            } else if (enc == 4ull) {
                op.kind = AbbrevKind::Char6;
                op.arg  = 6u;
            } else if (enc == 5ull) {
                op.kind = AbbrevKind::Blob;
            } else {
                return false;
            }
        }
        out.push_back(op);
    }
    return true;
}

struct ValEntry {
    bool    isInt = false;
    int64_t iVal  = 0;
};

struct MdEntry {
    enum class Kind : uint8_t { Empty = 0, String = 1, IntVal = 2, Node = 3 };
    Kind                kind = Kind::Empty;
    int64_t             iVal = 0;
    std::string         str;
    std::vector<int32_t> ops; // -1 = null, >=0 = md_idx
};

struct ParsedBitcode {
    bool                                            ok         = false;
    bool                                            hasDiscard = false;
    std::vector<MdEntry>                            md;
    std::unordered_map<std::string, std::vector<uint32_t>> namedMd;
};

bool ParseBitcodeStream(const uint8_t* bc, size_t bcLen, ParsedBitcode& out) noexcept {
    if (bc == nullptr || bcLen < 8u || bc[0] != 0x42u || bc[1] != 0x43u || bc[2] != 0xC0u || bc[3] != 0xDEu) {
        return false;
    }

    BitReader br(bc + 4u, bcLen - 4u);
    std::unordered_map<uint32_t, std::vector<AbbrevDef>> blockInfoAbbrevs;

    struct BlockFrame {
        uint32_t               blockId     = 0u;
        uint32_t               abbrevWidth = 2u;
        std::vector<AbbrevDef> localAbbrevs;
    };
    std::vector<BlockFrame> stack;
    stack.reserve(8u);
    stack.push_back(BlockFrame{ 0u, 2u, {} });

    std::vector<ValEntry> valList;
    valList.reserve(128u);
    out.md.reserve(256u);

    uint32_t    blockInfoTargetId = 0u;
    std::string pendingMdName;
    bool        hasPendingMdName  = false;
    std::vector<uint64_t> vals;
    vals.reserve(64u);

    while (!stack.empty() && !br.AtEnd()) {
        auto& frame = stack.back();
        const uint32_t bid  = frame.blockId;
        const uint64_t code = br.Read(frame.abbrevWidth);

        if (code == 0ull) { // END_BLOCK
            br.Align32();
            stack.pop_back();
            continue;
        }
        if (code == 1ull) { // ENTER_SUBBLOCK
            const uint32_t subId    = static_cast<uint32_t>(br.ReadVbr(8u));
            const uint32_t subAbw   = static_cast<uint32_t>(br.ReadVbr(4u));
            br.Align32();
            const uint64_t subWords = br.Read(32u);
            const size_t   subEnd   = br.BitPos() + static_cast<size_t>(subWords) * 32u;
            // Enter MODULE(8), BLOCKINFO(0), CONSTANTS(11), VALUE_SYMTAB(14), METADATA(15); skip all others
            if (subAbw >= 2u && subAbw <= 32u && stack.size() < 16u &&
                (subId == 8u || subId == 0u || subId == 11u || subId == 14u || subId == 15u)) {
                stack.push_back(BlockFrame{ subId, subAbw, {} });
            } else {
                br.SeekBit(subEnd);
            }
            continue;
        }
        if (code == 2ull) { // DEFINE_ABBREV
            AbbrevDef def;
            if (!ReadAbbrevDef(br, def)) return false;
            if (bid == 0u) {
                blockInfoAbbrevs[blockInfoTargetId].push_back(std::move(def));
            } else {
                frame.localAbbrevs.push_back(std::move(def));
            }
            continue;
        }

        uint64_t recCode = 0ull;
        vals.clear();
        if (code == 3ull) { // UNABBREV_RECORD
            recCode = br.ReadVbr(6u);
            const uint64_t nops = br.ReadVbr(6u);
            if (nops > 4096ull) return false;
            for (uint64_t i = 0ull; i < nops; ++i) {
                vals.push_back(br.ReadVbr(6u));
            }
        } else {
            const size_t idx = static_cast<size_t>(code - 4ull);
            const AbbrevDef* defPtr = nullptr;
            auto biIt = blockInfoAbbrevs.find(bid);
            const size_t biCount = (biIt != blockInfoAbbrevs.end()) ? biIt->second.size() : 0u;
            if (idx < biCount) {
                defPtr = &biIt->second[idx];
            } else if (idx - biCount < frame.localAbbrevs.size()) {
                defPtr = &frame.localAbbrevs[idx - biCount];
            }
            if (defPtr == nullptr || defPtr->empty()) return false;
            for (size_t oi = 0u; oi < defPtr->size(); ++oi) {
                const auto& op = (*defPtr)[oi];
                if (op.kind == AbbrevKind::Array) {
                    const uint64_t n = br.ReadVbr(6u);
                    if (n > 4096ull) return false;
                    for (uint64_t ai = 0ull; ai < n; ++ai) {
                        const uint64_t v = DecodeScalarOp(br, op.elemKind, op.elemArg);
                        if (oi == 0u && ai == 0u) recCode = v;
                        else vals.push_back(v);
                    }
                } else if (op.kind == AbbrevKind::Blob) {
                    const uint64_t n = br.ReadVbr(6u);
                    br.SkipBlob(n);
                } else {
                    const uint64_t v = DecodeScalarOp(br, op.kind, op.arg);
                    if (oi == 0u) recCode = v;
                    else vals.push_back(v);
                }
            }
        }

        if (bid == 0u) { // BLOCKINFO
            if (recCode == 1ull && !vals.empty()) {
                blockInfoTargetId = static_cast<uint32_t>(vals[0]);
            }
        } else if (bid == 8u) { // MODULE_BLOCK
            // GlobalVar(7), Function(8), Alias(9) allocate module value slots
            if (recCode == 7ull || recCode == 8ull || recCode == 9ull) {
                valList.push_back(ValEntry{ false, 0 });
            }
        } else if (bid == 11u) { // CONSTANTS_BLOCK
            if (recCode == 1ull) {
                // SETTYPE: does not allocate a value
            } else if (recCode == 2ull) {
                valList.push_back(ValEntry{ true, 0 }); // CST_CODE_NULL -> 0
            } else if (recCode == 4ull && !vals.empty()) {
                const uint64_t raw = vals[0];
                const int64_t sv   = ((raw & 1ull) != 0ull)
                    ? -static_cast<int64_t>(raw >> 1u)
                    :  static_cast<int64_t>(raw >> 1u);
                valList.push_back(ValEntry{ true, sv });
            } else if (recCode >= 3ull && recCode <= 23ull) {
                valList.push_back(ValEntry{ false, 0 });
            }
        } else if (bid == 14u) { // VALUE_SYMTAB_BLOCK
            if (recCode == 1ull && vals.size() > 1u) {
                std::string sym;
                sym.reserve(vals.size() - 1u);
                for (size_t i = 1u; i < vals.size(); ++i) {
                    sym.push_back(static_cast<char>(vals[i] & 0xFFu));
                }
                if (sym == "dx.op.discard") {
                    out.hasDiscard = true;
                }
            }
        } else if (bid == 15u) { // METADATA_BLOCK
            if (recCode == 1ull) { // METADATA_STRING_OLD
                MdEntry e{};
                e.kind = MdEntry::Kind::String;
                e.str.reserve(vals.size());
                for (uint64_t c : vals) e.str.push_back(static_cast<char>(c & 0xFFu));
                out.md.push_back(std::move(e));
            } else if (recCode == 2ull) { // METADATA_VALUE: [type, valId]
                MdEntry e{};
                if (vals.size() >= 2u && vals[1] < valList.size() && valList[static_cast<size_t>(vals[1])].isInt) {
                    e.kind = MdEntry::Kind::IntVal;
                    e.iVal = valList[static_cast<size_t>(vals[1])].iVal;
                }
                out.md.push_back(std::move(e));
            } else if (recCode == 3ull || recCode == 8ull) { // METADATA_NODE / DISTINCT_NODE
                MdEntry e{};
                e.kind = MdEntry::Kind::Node;
                e.ops.reserve(vals.size());
                for (uint64_t v : vals) {
                    e.ops.push_back((v > 0ull) ? static_cast<int32_t>(v - 1ull) : -1);
                }
                out.md.push_back(std::move(e));
            } else if (recCode == 4ull) { // METADATA_NAME (does not allocate md slot)
                pendingMdName.clear();
                pendingMdName.reserve(vals.size());
                for (uint64_t c : vals) pendingMdName.push_back(static_cast<char>(c & 0xFFu));
                hasPendingMdName = true;
            } else if (recCode == 10ull) { // METADATA_NAMED_NODE (does not allocate md slot)
                if (hasPendingMdName) {
                    auto& dst = out.namedMd[pendingMdName];
                    dst.clear();
                    dst.reserve(vals.size());
                    for (uint64_t v : vals) dst.push_back(static_cast<uint32_t>(v));
                    hasPendingMdName = false;
                }
            } else if (recCode != 6ull && recCode != 11ull) {
                // KIND(6) and ATTACHMENT(11) do not allocate md slots; other debug nodes do
                out.md.push_back(MdEntry{});
            }
        }
    }

    out.ok = true;
    return true;
}

void ApplyParsedReflection(const ParsedBitcode& pb, DxilShaderReflection& out) noexcept {
    if (pb.hasDiscard) out.hasDiscard = true;

    const auto getMd = [&](int32_t idx) noexcept -> const MdEntry* {
        if (idx < 0 || static_cast<size_t>(idx) >= pb.md.size()) return nullptr;
        return &pb.md[static_cast<size_t>(idx)];
    };

    // 1. Extract cbuffer struct field names & exact 16-byte register offsets from dx.typeAnnotations
    if (auto it = pb.namedMd.find("dx.typeAnnotations"); it != pb.namedMd.end()) {
        for (uint32_t rootId : it->second) {
            const MdEntry* rn = getMd(static_cast<int32_t>(rootId));
            if (rn == nullptr || rn->kind != MdEntry::Kind::Node || rn->ops.size() < 2u) continue;
            const MdEntry* tag0 = getMd(rn->ops[0]);
            if (tag0 == nullptr || tag0->kind != MdEntry::Kind::IntVal || tag0->iVal != 0) continue; // 0 = struct annotations
            for (size_t i = 1u; i + 1u < rn->ops.size(); i += 2u) {
                const MdEntry* sa = getMd(rn->ops[i + 1u]);
                if (sa == nullptr || sa->kind != MdEntry::Kind::Node) continue;
                for (size_t fi = 1u; fi < sa->ops.size(); ++fi) {
                    const MdEntry* fn = getMd(sa->ops[fi]);
                    if (fn == nullptr || fn->kind != MdEntry::Kind::Node) continue;
                    int64_t byteOff = -1;
                    const std::string* fieldName = nullptr;
                    for (size_t j = 0u; j + 1u < fn->ops.size(); j += 2u) {
                        const MdEntry* tk = getMd(fn->ops[j]);
                        if (tk == nullptr || tk->kind != MdEntry::Kind::IntVal) continue;
                        if (tk->iVal == 3) { // field byte offset
                            const MdEntry* ov = getMd(fn->ops[j + 1u]);
                            if (ov != nullptr && ov->kind == MdEntry::Kind::IntVal) byteOff = ov->iVal;
                        } else if (tk->iVal == 6) { // field name
                            const MdEntry* nv = getMd(fn->ops[j + 1u]);
                            if (nv != nullptr && nv->kind == MdEntry::Kind::String) fieldName = &nv->str;
                        }
                    }
                    if (fieldName == nullptr || byteOff < 0 || (byteOff & 15) != 0) continue;
                    const uint64_t reg64 = static_cast<uint64_t>(byteOff >> 4);
                    if (reg64 >= 255ull) continue;
                    const uint8_t reg = static_cast<uint8_t>(reg64);
                    const std::string& n = *fieldName;
                    // VertexUniforms fields
                    if      (n == "u_model")                 out.vsModelReg     = reg;
                    else if (n == "Bones")                   out.vsBonesReg     = reg;
                    else if (n == "UVAnimation")             out.vsUvAnimReg    = reg;
                    else if (n == "UVScale")                 out.vsHasUvScale   = true;
                    else if (n == "PrevWorld")               out.vsHasPrevWorld = true;
                    // FragmentUniforms fields (safe even if also named OverlayColor in VS — caller reads VS vs PS fields)
                    if      (n == "OverlayColor")            out.psOverlayReg     = reg;
                    else if (n == "ColorBased")              out.psColorBasedReg  = reg;
                    else if (n == "MatColor" || n == "MatColor0") out.psMatColorReg = reg;
                    else if (n == "ChangeColor")             out.psChangeColorReg = reg;
                    else if (n == "MultiplicativeTintColor") out.psTintColorReg   = reg;
                    else if (n == "GlintColor")              out.psGlintColorReg  = reg;
                    else if (n == "DiscardValue")            out.psDiscardValReg  = reg;
                    else if (n == "ActorFPEpsilon")          out.psFpEpsilonReg   = reg;
                    else if (n == "TintedAlphaTestEnabled")  out.psTintedAlphaReg = reg;
                    else if (n == "UseAlphaRewrite")         out.psUseAlphaRewReg = reg;
                }
            }
        }
    }

    // 2. Extract declared SRV texture registers (t0/t1/t2) from dx.resources
    if (auto it = pb.namedMd.find("dx.resources"); it != pb.namedMd.end()) {
        for (uint32_t rid : it->second) {
            const MdEntry* rn = getMd(static_cast<int32_t>(rid));
            if (rn == nullptr || rn->kind != MdEntry::Kind::Node || rn->ops.empty()) continue;
            const MdEntry* srvs = getMd(rn->ops[0]);
            if (srvs == nullptr || srvs->kind != MdEntry::Kind::Node) continue;
            for (int32_t sid : srvs->ops) {
                const MdEntry* sn = getMd(sid);
                if (sn == nullptr || sn->kind != MdEntry::Kind::Node || sn->ops.size() < 6u) continue;
                const MdEntry* rreg = getMd(sn->ops[4]);
                if (rreg != nullptr && rreg->kind == MdEntry::Kind::IntVal && rreg->iVal >= 0 && rreg->iVal < 8) {
                    out.srvMask |= static_cast<uint8_t>(1u << static_cast<uint32_t>(rreg->iVal));
                }
            }
        }
    }
}

bool ExtractProgramBitcode(const uint8_t* pay, uint32_t payLen, const uint8_t*& outBc, size_t& outLen) noexcept {
    // DxilProgramHeader: ProgramVersion(4), SizeInUint32(4), DxilMagic(4), DxilVersion(4), BitcodeOffset(4), BitcodeSize(4)
    if (pay == nullptr || payLen < 24u) return false;
    if (pay[8] != 'D' || pay[9] != 'X' || pay[10] != 'I' || pay[11] != 'L') return false;
    uint32_t bcOff = 0u, bcSize = 0u;
    std::memcpy(&bcOff,  pay + 16u, 4u);
    std::memcpy(&bcSize, pay + 20u, 4u);
    const size_t start = 8u + static_cast<size_t>(bcOff);
    if (start >= payLen || bcSize < 8u || start + bcSize > payLen) return false;
    outBc  = pay + start;
    outLen = bcSize;
    return true;
}

} // namespace

bool ReflectDxilShader(const void* bytecode, size_t byteLength, DxilShaderReflection& out) noexcept {
    out = {};
    if (bytecode == nullptr || byteLength < 36u) return false;
    const auto* bytes = static_cast<const uint8_t*>(bytecode);
    if (bytes[0] != 'D' || bytes[1] != 'X' || bytes[2] != 'B' || bytes[3] != 'C') return false;

    uint32_t chunkCount = 0u;
    std::memcpy(&chunkCount, bytes + 28u, 4u);
    if (chunkCount == 0u || chunkCount > 64u || 32u + static_cast<size_t>(chunkCount) * 4u > byteLength) {
        return false;
    }

    const uint8_t* dxilBc = nullptr; size_t dxilLen = 0u;
    const uint8_t* statBc = nullptr; size_t statLen = 0u;
    for (uint32_t ci = 0u; ci < chunkCount; ++ci) {
        uint32_t cOff = 0u;
        std::memcpy(&cOff, bytes + 32u + static_cast<size_t>(ci) * 4u, 4u);
        if (static_cast<size_t>(cOff) + 8u > byteLength) continue;
        uint32_t cSize = 0u;
        std::memcpy(&cSize, bytes + cOff + 4u, 4u);
        const size_t pOff = static_cast<size_t>(cOff) + 8u;
        if (pOff + cSize > byteLength) continue;
        if (std::memcmp(bytes + cOff, "DXIL", 4u) == 0) {
            ExtractProgramBitcode(bytes + pOff, cSize, dxilBc, dxilLen);
        } else if (std::memcmp(bytes + cOff, "STAT", 4u) == 0) {
            ExtractProgramBitcode(bytes + pOff, cSize, statBc, statLen);
        }
    }

    if (dxilBc == nullptr && statBc == nullptr) return false;

    bool anyOk = false;
    if (dxilBc != nullptr) {
        ParsedBitcode pb;
        if (ParseBitcodeStream(dxilBc, dxilLen, pb) && pb.ok) {
            ApplyParsedReflection(pb, out);
            anyOk = true;
        }
    }
    if (statBc != nullptr) {
        ParsedBitcode pb;
        if (ParseBitcodeStream(statBc, statLen, pb) && pb.ok) {
            ApplyParsedReflection(pb, out);
            anyOk = true;
        }
    }
    out.valid = anyOk;
    return anyOk;
}

} // namespace vibrantpt::dxr
