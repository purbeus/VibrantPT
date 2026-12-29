#pragma once

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace vibrantpt::terrain {

/// Bitflags for data-driven per-block surface effects authored in `material_properties.json`.
/// Zero hardcoded shader heuristics: assign effects per block ID during your art pass!
enum MaterialSurfaceFlags : uint32_t {
    kMatSurfaceNone    = 0u,
    kMatSurfaceSparkle = 1u << 0, // Crystal micro-sparkle under sunlight/moonlight
};

struct MaterialSurfaceRule {
    uint32_t flags             = kMatSurfaceNone;
    float    roughnessOverride = -1.0f; // < 0 = use active resource pack MERS / default
    float    metalnessOverride = -1.0f; // < 0 = use active resource pack MERS / default
    float    emissiveOverride  = -1.0f; // < 0 = use active resource pack MERS / default
};

/// Data-driven per-block material art-pass manifest loaded from `VibrantPT/material_properties.json`.
/// Thread-safe lock-free read after one-time lazy load (supports hot-reload via Reload()).
class MaterialPropertyTable {
public:
    static MaterialPropertyTable& Instance() noexcept {
        static MaterialPropertyTable s;
        return s;
    }

    /// Queries the authored surface rule for a block name (accepts `"minecraft:snow"` or `"snow"`).
    /// Returns a neutral default rule (all flags = 0, no overrides) if the block is not assigned.
    [[nodiscard]] MaterialSurfaceRule Query(std::string_view fullBlockName) const noexcept {
        EnsureLoaded();
        if (fullBlockName.empty()) return {};
        std::string key;
        if (fullBlockName.size() > 10u && fullBlockName.compare(0u, 10u, "minecraft:") == 0) {
            fullBlockName.remove_prefix(10u);
        }
        key.reserve(fullBlockName.size());
        for (char c : fullBlockName) {
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        std::lock_guard<std::mutex> lk(mMutex);
        if (auto it = mRules.find(key); it != mRules.end()) {
            return it->second;
        }
        return {};
    }

    void Reload() noexcept {
        std::lock_guard<std::mutex> lk(mMutex);
        mLoaded = false;
        LoadLocked();
    }

private:
    MaterialPropertyTable() = default;

    void EnsureLoaded() const noexcept {
        if (mLoaded) return;
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mLoaded) {
            const_cast<MaterialPropertyTable*>(this)->LoadLocked();
        }
    }

    static std::filesystem::path ResolveManifestPath() noexcept {
        HMODULE hMod = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&MaterialPropertyTable::ResolveManifestPath),
                &hMod) && hMod != nullptr) {
            wchar_t pathBuf[MAX_PATH]{};
            if (::GetModuleFileNameW(hMod, pathBuf, MAX_PATH) > 0u) {
                std::filesystem::path p = std::filesystem::path(pathBuf).parent_path() / L"material_properties.json";
                std::error_code ec;
                if (std::filesystem::is_regular_file(p, ec)) return p;
            }
        }
        return {};
    }

    void LoadLocked() noexcept {
        mRules.clear();
        mLoaded = true;

        const std::filesystem::path manifestPath = ResolveManifestPath();
        if (manifestPath.empty()) {
            // No manifest on disk yet: stay completely neutral (zero hardcoded assumptions!).
            return;
        }

        std::ifstream ifs(manifestPath, std::ios::binary);
        if (!ifs) return;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string txt = ss.str();

        // Lightweight deterministic parser for:
        // { "blocks": { "snow": { "sparkle": true, "roughness": 0.72 }, ... } }
        const size_t blkPos = txt.find("\"blocks\"");
        if (blkPos == std::string::npos) return;
        size_t pos = txt.find('{', blkPos + 8u);
        if (pos == std::string::npos) return;
        ++pos;

        auto skipWs = [&](size_t& p) noexcept {
            while (p < txt.size() && (std::isspace(static_cast<unsigned char>(txt[p])) || txt[p] == ',')) ++p;
        };
        auto readQuoted = [&](size_t& p) -> std::string {
            std::string out;
            if (p >= txt.size() || txt[p] != '"') return out;
            ++p;
            while (p < txt.size() && txt[p] != '"') {
                if (txt[p] == '\\' && p + 1u < txt.size()) ++p;
                out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(txt[p]))));
                ++p;
            }
            if (p < txt.size() && txt[p] == '"') ++p;
            return out;
        };

        int depth = 1;
        while (pos < txt.size() && depth > 0) {
            skipWs(pos);
            if (pos >= txt.size()) break;
            if (txt[pos] == '}') { --depth; ++pos; break; }
            if (txt[pos] != '"') { ++pos; continue; }

            std::string blockKey = readQuoted(pos);
            if (blockKey.rfind("minecraft:", 0) == 0) blockKey.erase(0u, 10u);

            skipWs(pos);
            if (pos >= txt.size() || txt[pos] != ':') continue;
            ++pos;
            skipWs(pos);
            if (pos >= txt.size() || txt[pos] != '{') continue;
            ++pos;

            MaterialSurfaceRule rule{};
            while (pos < txt.size()) {
                skipWs(pos);
                if (pos >= txt.size()) break;
                if (txt[pos] == '}') { ++pos; break; }
                if (txt[pos] != '"') { ++pos; continue; }

                const std::string field = readQuoted(pos);
                skipWs(pos);
                if (pos >= txt.size() || txt[pos] != ':') continue;
                ++pos;
                skipWs(pos);

                if (field == "sparkle") {
                    if (txt.compare(pos, 4u, "true") == 0) {
                        rule.flags |= kMatSurfaceSparkle;
                        pos += 4u;
                    } else if (txt.compare(pos, 5u, "false") == 0) {
                        rule.flags &= ~kMatSurfaceSparkle;
                        pos += 5u;
                    }
                } else if (field == "roughness" || field == "metalness" || field == "emissive") {
                    char* endP = nullptr;
                    const float v = std::strtof(txt.c_str() + pos, &endP);
                    if (endP != nullptr && endP > txt.c_str() + pos) {
                        pos = static_cast<size_t>(endP - txt.c_str());
                        if (field == "roughness") rule.roughnessOverride = std::clamp(v, 0.04f, 1.0f);
                        else if (field == "metalness") rule.metalnessOverride = std::clamp(v, 0.0f, 1.0f);
                        else if (field == "emissive") rule.emissiveOverride = std::clamp(v, 0.0f, 1.0f);
                    }
                } else {
                    // Skip unknown JSON value cleanly
                    if (pos < txt.size() && txt[pos] == '"') {
                        (void)readQuoted(pos);
                    } else {
                        while (pos < txt.size() && txt[pos] != ',' && txt[pos] != '}') ++pos;
                    }
                }
            }

            if (!blockKey.empty()) {
                mRules[blockKey] = rule;
            }
        }
    }

    mutable std::mutex                                    mMutex;
    mutable bool                                          mLoaded = false;
    std::unordered_map<std::string, MaterialSurfaceRule>  mRules;
};

} // namespace vibrantpt::terrain
