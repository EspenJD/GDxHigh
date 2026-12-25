#include "ExtraHighManager.hpp"
#include "image/XuhdMipmaps.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/Dispatch.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/ui/Label.hpp>
#include <Geode/utils/file.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

// Exact global-scope forward/ABI-compatible type names required so geode::Dispatch<Fn*>
// RTTI matches dankmeme.async-load-api and hiimjustin000.more_icons 100%.
namespace AsyncLoad {
    struct SpriteFrame {
        std::string name;
        cocos2d::CCPoint offset;
        cocos2d::CCSize sourceSize;
        cocos2d::CCRect textureRect;
        std::vector<std::string> aliases;
        bool textureRotated = false;
    };

    struct SpriteFrameMetadata {
        int format = -1;
        std::string textureFileName;
    };

    struct SpriteFrameData {
        SpriteFrameMetadata metadata;
        std::vector<SpriteFrame> frames;
    };

    struct ParseSpriteFramesOptions {
        std::unordered_set<std::string> ignoreFrames;
        bool passBufferOwnership = false;
    };
}

class IconInfoImpl;
class IconInfo {
private:
    std::shared_ptr<IconInfoImpl> m_impl;
public:
    IconInfo() = delete;
    IconInfo(IconInfo const&) = default;
    IconInfo(IconInfo&&) noexcept = default;
    IconInfo& operator=(IconInfo const&) = default;
    IconInfo& operator=(IconInfo&&) noexcept = default;
    ~IconInfo() = default;
};

namespace {
    // =========================================================================
    // 1. Geode 6.1.0 geode::BitmapFont interop (Geode Mod Menu / geode::Label)
    // =========================================================================
    using BitmapFontInitWithFileFn = bool(*)(geode::BitmapFont*, geode::ZStringView);
    BitmapFontInitWithFileFn s_origBitmapFontInitWithFile = nullptr;

    std::string formatScaledFloat(double val) {
        double rounded = std::round(val);
        if (std::fabs(val - rounded) < 1e-4) {
            return std::to_string(static_cast<long long>(rounded));
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.4f", val);
        std::string s(buf);
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
        return s;
    }

    std::string scaleXuhdFntContentsForGeode(std::string_view text, float invScale) {
        std::string out;
        out.reserve(text.size() + 256);

        auto scaleIntToken = [invScale](std::string_view val) -> std::string {
            auto parsed = geode::utils::numFromString<double>(val);
            if (!parsed) return std::string(val);
            return std::to_string(static_cast<long long>(std::llround(parsed.unwrap() * invScale)));
        };

        auto scaleFloatToken = [invScale](std::string_view val) -> std::string {
            auto parsed = geode::utils::numFromString<double>(val);
            if (!parsed) return std::string(val);
            return formatScaledFloat(parsed.unwrap() * invScale);
        };

        size_t pos = 0;
        while (pos < text.size()) {
            size_t lineEnd = text.find('\n', pos);
            bool hasNewline = (lineEnd != std::string_view::npos);
            std::string_view rawLine = hasNewline ? text.substr(pos, lineEnd - pos) : text.substr(pos);
            pos = hasNewline ? (lineEnd + 1) : text.size();

            bool hasCR = !rawLine.empty() && rawLine.back() == '\r';
            std::string_view line = hasCR ? rawLine.substr(0, rawLine.size() - 1) : rawLine;

            enum class LineKind { Other, Info, Common, Char, Kerning };
            LineKind kind = LineKind::Other;
            if (line.starts_with("char ")) kind = LineKind::Char;
            else if (line.starts_with("common ")) kind = LineKind::Common;
            else if (line.starts_with("kerning ")) kind = LineKind::Kerning;
            else if (line.starts_with("info ")) kind = LineKind::Info;

            if (kind == LineKind::Other) {
                out.append(rawLine);
                if (hasNewline) out.push_back('\n');
                continue;
            }

            size_t i = 0;
            while (i < line.size()) {
                // Copy whitespace verbatim
                size_t wsStart = i;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                out.append(line.substr(wsStart, i - wsStart));
                if (i >= line.size()) break;

                // Read token (respecting quoted values such as face="Pusab" or letter=" ")
                size_t tokStart = i;
                bool inQuotes = false;
                while (i < line.size()) {
                    char c = line[i];
                    if (c == '"') inQuotes = !inQuotes;
                    else if (!inQuotes && (c == ' ' || c == '\t')) break;
                    ++i;
                }
                std::string_view tok = line.substr(tokStart, i - tokStart);
                size_t eq = tok.find('=');
                if (eq == std::string_view::npos) {
                    out.append(tok);
                    continue;
                }

                std::string_view key = tok.substr(0, eq);
                std::string_view val = tok.substr(eq + 1);
                out.append(key);
                out.push_back('=');

                if (kind == LineKind::Char &&
                    (key == "x" || key == "y" || key == "width" || key == "height" ||
                     key == "xoffset" || key == "yoffset" || key == "xadvance")) {
                    out.append(scaleFloatToken(val));
                } else if (kind == LineKind::Common &&
                           (key == "lineHeight" || key == "base" || key == "scaleW" || key == "scaleH")) {
                    out.append(scaleIntToken(val));
                } else if (kind == LineKind::Kerning && key == "amount") {
                    out.append(scaleFloatToken(val));
                } else if (kind == LineKind::Info && key == "padding") {
                    size_t p = 0;
                    bool first = true;
                    while (p <= val.size()) {
                        size_t comma = val.find(',', p);
                        std::string_view part = (comma == std::string_view::npos)
                            ? val.substr(p)
                            : val.substr(p, comma - p);
                        if (!first) out.push_back(',');
                        first = false;
                        out.append(scaleIntToken(part));
                        if (comma == std::string_view::npos) break;
                        p = comma + 1;
                    }
                } else {
                    out.append(val);
                }
            }

            if (hasCR) out.push_back('\r');
            if (hasNewline) out.push_back('\n');
        }
        return out;
    }

    bool hookBitmapFontInitWithFile(geode::BitmapFont* self, geode::ZStringView fntFile) {
        auto& mgr = ExtraHighManager::get();
        auto* fu = CCFileUtils::sharedFileUtils();
        char const* fntCStr = fntFile.c_str();

        std::string resolvedFnt;
        std::string validatedAtlas;
        bool limitUnknown = false;
        bool validatedXuhd = extra_high_internal::resolveValidatedXuhdFont(
            fu, fntCStr, resolvedFnt, validatedAtlas, limitUnknown
        );

        if (validatedXuhd && self && !resolvedFnt.empty() && !validatedAtlas.empty()) {
            auto contentsRes = geode::utils::file::readString(resolvedFnt);
            if (contentsRes) {
                constexpr float invScale = 1.0f / ExtraHighManager::kExtraHighMultiplier;
                std::string scaled = scaleXuhdFntContentsForGeode(contentsRes.unwrap(), invScale);
                self->setFontFile(std::string(fntFile.view()));
                if (self->initWithContents(scaled)) {
                    self->setAtlasName(validatedAtlas);
                    if (mgr.isLoggingEnabled()) {
                        log::info(
                            "[ExtraHigh] Scaled geode::BitmapFont '{}' (atlas '{}') metrics by 0.5x",
                            resolvedFnt, validatedAtlas
                        );
                    }
                    return true;
                }
            }
            // Fallback to compatible non-xuhd font if scaled parse fails for any reason
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            return s_origBitmapFontInitWithFile(self, fntFile);
        }

        bool ok = s_origBitmapFontInitWithFile(self, fntFile);
        if (ok && self && fu && mgr.isExtraHighActiveForScaling()) {
            // Non-xuhd .fnt: ensure any redirected PNG-only -xuhd atlas fits GPU limits.
            auto atlasView = self->getAtlasName().view();
            if (!atlasView.empty()) {
                std::string atlasStr(atlasView);
                std::string resolvedAtlas = fu->fullPathForFilename(atlasStr.c_str(), false);
                if (ExtraHighManager::isXuhdPath(resolvedAtlas)) {
                    if (mgr.isTextureUsableForXuhd(resolvedAtlas)) {
                        if (atlasStr != resolvedAtlas) {
                            self->setAtlasName(resolvedAtlas);
                        }
                    } else {
                        std::string fb = ExtraHighManager::stripXuhdToUhd(resolvedAtlas);
                        std::string resolvedFb = fu->fullPathForFilename(fb.c_str(), false);
                        if (!resolvedFb.empty() && !ExtraHighManager::isXuhdPath(resolvedFb)) {
                            self->setAtlasName(resolvedFb);
                        }
                    }
                }
            }
        }
        return ok;
    }

    // =========================================================================
    // 2. dankmeme.async-load-api interop (Globed PreloadManager & AsyncLoad mods)
    // =========================================================================
    using AsyncGetPathForFilenameFn = std::string(*)(std::string_view, std::string_view);
    using AsyncFullPathWithSuffixFn = std::string(*)(std::string_view, std::optional<std::string_view>);
    using AsyncParseSpriteFramesFn = geode::Result<AsyncLoad::SpriteFrameData>(*)(
        void*, size_t, AsyncLoad::ParseSpriteFramesOptions const&
    );
    using AsyncGetSearchPathsFn = std::shared_ptr<std::vector<std::string>>(*)();
    using AsyncFileExistsFn = bool(*)(geode::ZStringView);

    // Set before the first hook is created and never reset, so a hook that ends up installed can
    // always pass through to the original, even if the rest of the interop could not be set up.
    AsyncGetPathForFilenameFn s_origAsyncGetPathForFilename = nullptr;
    AsyncFullPathWithSuffixFn s_origAsyncFullPathWithSuffix = nullptr;
    AsyncParseSpriteFramesFn s_origAsyncParseSpriteFrames = nullptr;
    AsyncGetSearchPathsFn s_asyncGetSearchPaths = nullptr;
    AsyncFileExistsFn s_asyncFileExists = nullptr;

    // parseSpriteFrames, getPathForFilename, fullPathForFilenameWithSuffix (in install order).
    std::array<Hook*, 3> s_asyncHooks{};
    // True only while all three hooks are enabled. Redirecting to a -xuhd.plist without halving its
    // frames would draw everything at twice the size, so without this every hook passes through.
    std::atomic<bool> s_asyncInteropActive{false};
    // Async Load API is loaded, but its interop could not be set up.
    bool s_asyncInteropUnavailable = false;

    thread_local bool s_inAsyncPathHook = false;

    struct ScopedAsyncPathGuard {
        bool prev;
        ScopedAsyncPathGuard() : prev(s_inAsyncPathHook) { s_inAsyncPathHook = true; }
        ~ScopedAsyncPathGuard() { s_inAsyncPathHook = prev; }
    };

    bool checkAsyncTextureUsableXuhd(std::string const& path) {
        if (path.empty() || !ExtraHighManager::isXuhdPath(path)) return false;
        auto status = ExtraHighManager::get().evaluateTextureGpuFit(path);
        return status == ExtraHighManager::GpuFitStatus::Fits ||
               status == ExtraHighManager::GpuFitStatus::LimitUnknown;
    }

    // Thread-safe image resolution across AsyncLoad's cached search paths respecting
    // strict per-search-path quality order (-xuhd -> -uhd -> -hd -> plain).
    std::string resolveAsyncImageAcrossSearchPaths(
        std::string const& requestedImage,
        std::vector<std::string> const& searchPaths
    ) {
        std::string xuhdCand = ExtraHighManager::makeXuhdFilename(requestedImage);
        std::string uhdCand = ExtraHighManager::makeUhdFilename(requestedImage);
        std::string hdCand = ExtraHighManager::makeHdFilename(requestedImage);
        std::string plainCand = ExtraHighManager::stripQualitySuffix(requestedImage);

        auto& mgr = ExtraHighManager::get();
        auto extraPaths = mgr.getExtraSearchPaths();
        for (auto const& ep : extraPaths) {
            if (!xuhdCand.empty()) {
                std::string found = s_origAsyncGetPathForFilename(xuhdCand, ep);
                if (checkAsyncTextureUsableXuhd(found)) return found;
            }
        }

        for (auto const& sp : searchPaths) {
            if (!xuhdCand.empty()) {
                std::string found = s_origAsyncGetPathForFilename(xuhdCand, sp);
                if (checkAsyncTextureUsableXuhd(found)) return found;
            }
            if (!uhdCand.empty()) {
                std::string found = s_origAsyncGetPathForFilename(uhdCand, sp);
                if (!found.empty()) return found;
            }
            if (!hdCand.empty()) {
                std::string found = s_origAsyncGetPathForFilename(hdCand, sp);
                if (!found.empty()) return found;
            }
            if (!plainCand.empty()) {
                std::string found = s_origAsyncGetPathForFilename(plainCand, sp);
                if (!found.empty()) return found;
            }
        }
        return {};
    }

    // Thread-safe atomic validation for a -xuhd.plist or -xuhd.fnt candidate in `searchPath`.
    bool validateAsyncXuhdDescriptorUncached(
        std::string const& foundDesc,
        std::string_view searchPath,
        std::vector<std::string> const* searchPaths,
        ExtraHighManager::PlistTexMetaResult& meta
    ) {
        std::string refTex;
        bool allowSiblingFallback = false;

        if (ExtraHighManager::isPlistExtension(foundDesc)) {
            meta = ExtraHighManager::extractPlistTextureFileName(foundDesc);
            if (meta.status == ExtraHighManager::PlistTexMetaStatus::ParseError) {
                return false;
            }
            refTex = meta.textureFileName;
            allowSiblingFallback = (meta.status == ExtraHighManager::PlistTexMetaStatus::Absent);
        } else if (ExtraHighManager::isFntExtension(foundDesc)) {
            refTex = ExtraHighManager::extractFntPageFileName(foundDesc);
        } else {
            return true;
        }

        if (!refTex.empty()) {
            // 1. Check exact texture within the SAME search path first (handles both
            //    "icons/player_02-xuhd.png" under pack root AND "GJ_GameSheet-xuhd.png").
            std::string xuhdRef = ExtraHighManager::makeXuhdFilename(refTex);
            if (!xuhdRef.empty()) {
                std::string inSameSp = s_origAsyncGetPathForFilename(xuhdRef, searchPath);
                if (checkAsyncTextureUsableXuhd(inSameSp)) {
                    // Verify no higher-priority search path overrides this texture with non-xuhd!
                    if (searchPaths) {
                        std::string winning = resolveAsyncImageAcrossSearchPaths(refTex, *searchPaths);
                        if (!winning.empty() && !ExtraHighManager::isXuhdPath(winning)) {
                            return false;
                        }
                    }
                    return true;
                }
            }

            // 2. Check directly beside descriptor (relative to descriptor's directory)
            {
                std::string descDir = ExtraHighManager::directoryPart(foundDesc);
                std::string relInDir = ExtraHighManager::joinRelativeToDir(descDir, refTex);
                std::string xuhdInDir = ExtraHighManager::makeXuhdFilename(relInDir);
                if (!xuhdInDir.empty() && s_asyncFileExists(xuhdInDir) &&
                    checkAsyncTextureUsableXuhd(xuhdInDir)) {
                    return true;
                }
            }

            // 3. Fallback: validate winning texture across search paths
            if (searchPaths) {
                std::string winning = resolveAsyncImageAcrossSearchPaths(refTex, *searchPaths);
                if (checkAsyncTextureUsableXuhd(winning)) {
                    return true;
                }
            }
            return false;
        }

        if (allowSiblingFallback) {
            constexpr std::array<std::string_view, 4> kExts = { ".png", ".webp", ".jpg", ".jpeg" };
            for (auto ext : kExts) {
                std::string sibling = ExtraHighManager::replaceExtension(foundDesc, ext);
                if (s_asyncFileExists(sibling) && checkAsyncTextureUsableXuhd(sibling)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Caches the validation until the next reload, and marks accepted plists so that
    // hookAsyncParseSpriteFrames recognizes their contents.
    bool validateAsyncXuhdDescriptor(std::string const& foundDesc, std::string_view searchPath) {
        auto& mgr = ExtraHighManager::get();
        auto searchPaths = s_asyncGetSearchPaths();

        std::vector<ExtraHighManager::SearchCandidate> hashedPaths;
        for (auto& path : mgr.getExtraSearchPaths()) {
            hashedPaths.push_back({std::move(path), true});
        }
        if (searchPaths) {
            for (auto const& path : *searchPaths) {
                hashedPaths.push_back({path, false});
            }
        }
        size_t const searchPathHash = ExtraHighManager::hashSearchPaths(hashedPaths);
        std::string const key = fmt::format("async-load|{}|{}", searchPath, foundDesc);
        if (auto cached = mgr.findDescriptorPairing(key, searchPathHash)) {
            return !cached->empty();
        }

        uint64_t const epoch = mgr.descriptorCacheEpoch();
        bool const limitKnown = mgr.isMaxTextureSizeKnown();
        ExtraHighManager::PlistTexMetaResult meta;
        bool const valid = validateAsyncXuhdDescriptorUncached(
            foundDesc, searchPath, searchPaths.get(), meta
        );
        if (valid) {
            mgr.rememberXuhdPlistContents(meta);
        }
        // A texture accepted before the GPU limit is known has to be checked again later.
        if (limitKnown) {
            mgr.storeDescriptorPairing(key, searchPathHash, valid ? foundDesc : std::string{}, epoch);
        }
        return valid;
    }

    std::string hookAsyncGetPathForFilename(std::string_view filename, std::string_view searchPath) {
        auto& mgr = ExtraHighManager::get();
        if (!s_asyncInteropActive.load(std::memory_order_acquire) ||
            s_inAsyncPathHook ||
            ExtraHighManager::isXuhdResolutionBypassed() ||
            !mgr.isExtraHighActiveForScaling() ||
            filename.empty() ||
            searchPath.empty()) {
            return s_origAsyncGetPathForFilename(filename, searchPath);
        }

        // Redirect images and plists through AsyncLoad (fonts go through CCBMFontConfiguration /
        // FontObject / geode::BitmapFont hooks; AsyncLoad::loadFont is not scaled here).
        if (ExtraHighManager::hasUhdSuffix(filename) &&
            (ExtraHighManager::isImageExtension(filename) || ExtraHighManager::isPlistExtension(filename))) {
            std::string xuhdName = ExtraHighManager::makeXuhdFilename(filename);
            if (!xuhdName.empty()) {
                ScopedAsyncPathGuard guard;
                std::string found = s_origAsyncGetPathForFilename(xuhdName, searchPath);
                if (!found.empty()) {
                    bool valid = ExtraHighManager::isImageExtension(found)
                        ? checkAsyncTextureUsableXuhd(found)
                        : validateAsyncXuhdDescriptor(found, searchPath);
                    if (valid) {
                        return found;
                    }
                }
            }
        }

        return s_origAsyncGetPathForFilename(filename, searchPath);
    }

    std::string hookAsyncFullPathWithSuffix(
        std::string_view input,
        std::optional<std::string_view> applySuffix
    ) {
        auto& mgr = ExtraHighManager::get();
        if (s_asyncInteropActive.load(std::memory_order_acquire) &&
            !s_inAsyncPathHook &&
            !ExtraHighManager::isXuhdResolutionBypassed() &&
            mgr.isExtraHighActiveForScaling() &&
            !input.empty() &&
            (ExtraHighManager::isImageExtension(input) || ExtraHighManager::isPlistExtension(input))) {
            bool requestingUhd = (applySuffix.has_value() && *applySuffix == "-uhd") ||
                                 (!applySuffix.has_value() && ExtraHighManager::hasUhdSuffix(input));
            if (requestingUhd) {
                auto extraPaths = mgr.getExtraSearchPaths();
                if (!extraPaths.empty()) {
                    std::string xuhdName = ExtraHighManager::makeXuhdFilename(input);
                    if (!xuhdName.empty()) {
                        ScopedAsyncPathGuard guard;
                        for (auto const& ep : extraPaths) {
                            std::string found = s_origAsyncGetPathForFilename(xuhdName, ep);
                            if (!found.empty()) {
                                bool valid = ExtraHighManager::isImageExtension(found)
                                    ? checkAsyncTextureUsableXuhd(found)
                                    : validateAsyncXuhdDescriptor(found, ep);
                                if (valid) {
                                    return found;
                                }
                            }
                        }
                    }
                }
            }
        }

        return s_origAsyncFullPathWithSuffix(input, applySuffix);
    }

    geode::Result<AsyncLoad::SpriteFrameData> hookAsyncParseSpriteFrames(
        void* data,
        size_t size,
        AsyncLoad::ParseSpriteFramesOptions const& options
    ) {
        auto& mgr = ExtraHighManager::get();
        if (!mgr.isExtraHighActiveForScaling()) {
            return s_origAsyncParseSpriteFrames(data, size, options);
        }

        // Has to be checked first: the parser may modify the buffer or take ownership of it.
        bool const isKnownXuhd = mgr.isKnownXuhdPlistContents(data, size);

        auto res = s_origAsyncParseSpriteFrames(data, size, options);
        if (!res) return res;

        auto& sfData = res.unwrap();
        if (isKnownXuhd || ExtraHighManager::isXuhdPath(sfData.metadata.textureFileName)) {
            constexpr float invScale = 1.0f / ExtraHighManager::kExtraHighMultiplier;
            for (auto& frame : sfData.frames) {
                frame.textureRect.origin.x *= invScale;
                frame.textureRect.origin.y *= invScale;
                frame.textureRect.size.width *= invScale;
                frame.textureRect.size.height *= invScale;
                frame.offset.x *= invScale;
                frame.offset.y *= invScale;
                frame.sourceSize.width *= invScale;
                frame.sourceSize.height *= invScale;
            }
            if (mgr.isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Scaled AsyncLoad -xuhd plist '{}' ({} frames) by 0.5x",
                    sfData.metadata.textureFileName,
                    sfData.frames.size()
                );
            }
        }

        return res;
    }

    // =========================================================================
    // 3. hiimjustin000.more_icons interop
    //    More Icons only recognizes -uhd / -hd suffixes when scanning traditional
    //    texture packs, so it mistakenly registers *-xuhd.png files as bogus
    //    Low-quality (1x) custom icons, corrupting MenuGameLayer random icons and
    //    polluting the More Icons selector with broken duplicates.
    // =========================================================================
    using MoreIconsPreRefreshFn = void(*)();
    using MoreIconsRefreshFn = void(*)();
    using MoreIconsGetIconsFn = std::vector<IconInfo>*(*)(IconType);
    using MoreIconsGetShortNameFn = std::string const&(IconInfo::*)() const;
    using MoreIconsGetNameFn = std::string const&(IconInfo::*)() const;
    using MoreIconsGetAllTexturesFn = std::vector<std::string>(IconInfo::*)() const;

    MoreIconsPreRefreshFn s_moreIconsPreRefresh = nullptr;
    MoreIconsRefreshFn s_origMoreIconsRefresh = nullptr;
    MoreIconsGetIconsFn s_moreIconsGetIcons = nullptr;
    MoreIconsGetShortNameFn s_moreIconsGetShortName = nullptr;
    MoreIconsGetNameFn s_moreIconsGetName = nullptr;
    MoreIconsGetAllTexturesFn s_moreIconsGetAllTextures = nullptr;

    bool endsWithXuhdStem(std::string_view s) {
        if (s.size() < 5) return false;
        std::string_view tail = s.substr(s.size() - 5);
        return (tail[0] == '-') &&
               (tail[1] == 'x' || tail[1] == 'X') &&
               (tail[2] == 'u' || tail[2] == 'U') &&
               (tail[3] == 'h' || tail[3] == 'H') &&
               (tail[4] == 'd' || tail[4] == 'D');
    }

    bool isBogusMoreIconsXuhdEntry(IconInfo const& info) {
        if (s_moreIconsGetShortName) {
            std::string const& sn = (info.*s_moreIconsGetShortName)();
            if (endsWithXuhdStem(sn)) return true;
        }
        if (s_moreIconsGetName) {
            std::string const& nm = (info.*s_moreIconsGetName)();
            if (endsWithXuhdStem(nm)) return true;
        }
        if (s_moreIconsGetAllTextures) {
            auto textures = (info.*s_moreIconsGetAllTextures)();
            for (auto const& tex : textures) {
                if (ExtraHighManager::isXuhdPath(tex)) return true;
            }
        }
        return false;
    }

    bool hasBogusMoreIconsXuhdEntries() {
        if (!s_moreIconsGetIcons) return false;

        constexpr std::array<IconType, 12> kAllIconTypes = {
            IconType::Cube,
            IconType::Ship,
            IconType::Ball,
            IconType::Ufo,
            IconType::Wave,
            IconType::Robot,
            IconType::Spider,
            IconType::Swing,
            IconType::Jetpack,
            IconType::DeathEffect,
            IconType::Special,
            IconType::ShipFire
        };

        for (IconType type : kAllIconTypes) {
            auto* vec = s_moreIconsGetIcons(type);
            if (!vec || vec->empty()) continue;
            for (auto const& info : *vec) {
                if (isBogusMoreIconsXuhdEntry(info)) return true;
            }
        }
        return false;
    }

    size_t purgeBogusMoreIconsXuhdEntries() {
        if (!s_moreIconsGetIcons) return 0;

        constexpr std::array<IconType, 12> kAllIconTypes = {
            IconType::Cube,
            IconType::Ship,
            IconType::Ball,
            IconType::Ufo,
            IconType::Wave,
            IconType::Robot,
            IconType::Spider,
            IconType::Swing,
            IconType::Jetpack,
            IconType::DeathEffect,
            IconType::Special,
            IconType::ShipFire
        };

        size_t totalRemoved = 0;
        for (IconType type : kAllIconTypes) {
            auto* vec = s_moreIconsGetIcons(type);
            if (!vec || vec->empty()) continue;

            size_t before = vec->size();
            std::erase_if(*vec, [](IconInfo const& info) {
                return isBogusMoreIconsXuhdEntry(info);
            });
            totalRemoved += (before - vec->size());
        }

        if (totalRemoved > 0) {
            log::info(
                "[ExtraHigh] Filtered {} unrecognized -xuhd entries from More Icons traditional-pack scan",
                totalRemoved
            );
        }
        return totalRemoved;
    }

    void hookMoreIconsRefresh() {
        purgeBogusMoreIconsXuhdEntries();
        s_origMoreIconsRefresh();
    }

    template <typename FnPtr>
    FnPtr queryEventExport(std::string const& eventId) {
        FnPtr ptr = nullptr;
        geode::Dispatch<FnPtr*>(eventId).send(&ptr);
        return ptr;
    }

    // Hooks are only queued while Geode is still starting up, so check whether they really are on.
    bool areAsyncHooksEnabled() {
        return std::all_of(s_asyncHooks.begin(), s_asyncHooks.end(), [](Hook* hook) {
            return hook && hook->isEnabled();
        });
    }

    // All or nothing: either every hook works, or Async Load API keeps loading -uhd files.
    // `finalAttempt` is false during early load, when exports and hooks may not be ready yet.
    void installAsyncLoadInterop(bool finalAttempt) {
        if (s_asyncInteropActive.load(std::memory_order_acquire) || s_asyncInteropUnavailable) return;
        if (!Loader::get()->isModLoaded("dankmeme.async-load-api")) return;

        auto giveUp = [](std::string const& reason) {
            s_asyncInteropUnavailable = true;
            for (auto* hook : s_asyncHooks) {
                // A hook that cannot be disabled still passes everything through.
                if (hook && hook->isEnabled()) (void)hook->disable();
            }
            log::warn(
                "[ExtraHigh] dankmeme.async-load-api interop is off, textures loaded through it stay at High (-uhd): {}",
                reason
            );
        };

        if (!s_asyncHooks[0]) {
            auto parseFn = queryEventExport<AsyncParseSpriteFramesFn>("dankmeme.async-load-api/parseSpriteFrames");
            auto getPathFn = queryEventExport<AsyncGetPathForFilenameFn>("dankmeme.async-load-api/getPathForFilename");
            auto fullPathFn = queryEventExport<AsyncFullPathWithSuffixFn>("dankmeme.async-load-api/fullPathForFilenameWithSuffix");
            auto searchPathsFn = queryEventExport<AsyncGetSearchPathsFn>("dankmeme.async-load-api/getSearchPaths");
            auto fileExistsFn = queryEventExport<AsyncFileExistsFn>("dankmeme.async-load-api/fileExists");

            if (!parseFn || !getPathFn || !fullPathFn || !searchPathsFn || !fileExistsFn) {
                if (finalAttempt) {
                    giveUp(fmt::format(
                        "missing exports (parse={} getPath={} fullPath={} searchPaths={} fileExists={})",
                        parseFn != nullptr, getPathFn != nullptr, fullPathFn != nullptr,
                        searchPathsFn != nullptr, fileExistsFn != nullptr
                    ));
                }
                return;
            }

            s_origAsyncParseSpriteFrames = parseFn;
            s_origAsyncGetPathForFilename = getPathFn;
            s_origAsyncFullPathWithSuffix = fullPathFn;
            s_asyncGetSearchPaths = searchPathsFn;
            s_asyncFileExists = fileExistsFn;

            auto hookExport = [&](size_t index, auto original, auto detour, char const* name) {
                auto res = Mod::get()->hook(
                    reinterpret_cast<void*>(original), detour, name,
                    tulip::hook::TulipConvention::Default
                );
                if (!res) {
                    giveUp(fmt::format("could not hook {}: {}", name, res.unwrapErr()));
                    return false;
                }
                s_asyncHooks[index] = res.unwrap();
                return true;
            };
            if (!hookExport(0, parseFn, &hookAsyncParseSpriteFrames, "AsyncLoad::parseSpriteFrames") ||
                !hookExport(1, getPathFn, &hookAsyncGetPathForFilename, "AsyncLoad::getPathForFilename") ||
                !hookExport(2, fullPathFn, &hookAsyncFullPathWithSuffix, "AsyncLoad::fullPathForFilenameWithSuffix")) {
                return;
            }
        }

        if (areAsyncHooksEnabled()) {
            s_asyncInteropActive.store(true, std::memory_order_release);
            log::info("[ExtraHigh] Enabled dankmeme.async-load-api interop (async 8x icon/sheet loading)");
        } else if (finalAttempt) {
            giveUp("Geode did not enable all hooks");
        }
    }

    void installMoreIconsInterop() {
        if (s_origMoreIconsRefresh) return;
        if (!Loader::get()->isModLoaded("hiimjustin000.more_icons")) return;

        s_moreIconsPreRefresh = queryEventExport<MoreIconsPreRefreshFn>("hiimjustin000.more_icons/preRefreshIcons");
        auto refreshFn = queryEventExport<MoreIconsRefreshFn>("hiimjustin000.more_icons/refreshIcons");
        s_moreIconsGetIcons = queryEventExport<MoreIconsGetIconsFn>("hiimjustin000.more_icons/getIcons");
        s_moreIconsGetShortName = queryEventExport<MoreIconsGetShortNameFn>("hiimjustin000.more_icons/IconInfo::getShortName");
        s_moreIconsGetName = queryEventExport<MoreIconsGetNameFn>("hiimjustin000.more_icons/IconInfo::getName");
        s_moreIconsGetAllTextures = queryEventExport<MoreIconsGetAllTexturesFn>("hiimjustin000.more_icons/IconInfo::getAllTextures");

        // Without preRefresh, refreshing would lose the selected icons.
        if (s_moreIconsPreRefresh && refreshFn && s_moreIconsGetIcons &&
            (s_moreIconsGetShortName || s_moreIconsGetName || s_moreIconsGetAllTextures)) {
            s_origMoreIconsRefresh = refreshFn;
            auto res = Mod::get()->hook(
                reinterpret_cast<void*>(refreshFn),
                &hookMoreIconsRefresh,
                "more_icons::refreshIcons",
                tulip::hook::TulipConvention::Default
            );
            if (!res) {
                log::error("[ExtraHigh] Failed to hook more_icons::refreshIcons: {}", res.unwrapErr());
                s_origMoreIconsRefresh = nullptr;
            } else {
                log::info("[ExtraHigh] Enabled hiimjustin000.more_icons interop");
            }
        } else {
            log::warn(
                "[ExtraHigh] Failed to bind hiimjustin000.more_icons exports: preRefresh={} refresh={} getIcons={} shortName={} name={} textures={}",
                s_moreIconsPreRefresh != nullptr, refreshFn != nullptr, s_moreIconsGetIcons != nullptr,
                s_moreIconsGetShortName != nullptr, s_moreIconsGetName != nullptr, s_moreIconsGetAllTextures != nullptr
            );
        }
    }
}

namespace extra_high_internal {
    void installCoreInteropHooks() {
        if (!s_origBitmapFontInitWithFile) {
            uintptr_t addr = geode::addresser::getNonVirtual(&geode::BitmapFont::initWithFile);
            if (addr != 0) {
                s_origBitmapFontInitWithFile = reinterpret_cast<BitmapFontInitWithFileFn>(addr);
                auto res = Mod::get()->hook(
                    reinterpret_cast<void*>(addr),
                    &hookBitmapFontInitWithFile,
                    "geode::BitmapFont::initWithFile",
                    tulip::hook::TulipConvention::Default
                );
                if (!res) {
                    log::error("[ExtraHigh] Failed to hook geode::BitmapFont::initWithFile: {}", res.unwrapErr());
                    s_origBitmapFontInitWithFile = nullptr;
                }
            } else {
                log::error("[ExtraHigh] Failed to resolve geode::BitmapFont::initWithFile address");
            }
        }

        // Async Load API is also early-load and may already be loaded now.
        installAsyncLoadInterop(false);
    }

    void installModInteropHooks() {
        installAsyncLoadInterop(true);
        installMoreIconsInterop();
    }

    void prepareAsyncLoadMipmaps() {
        xuhd_mipmaps::clearAsyncLoadTextures();
        if (s_asyncInteropActive.load(std::memory_order_acquire)) {
            xuhd_mipmaps::installAsyncLoadHook(reinterpret_cast<void*>(s_asyncFileExists));
        }
    }

    void purgeMoreIconsXuhdEntries() {
        if (!s_origMoreIconsRefresh || !hasBogusMoreIconsXuhdEntries()) return;
        // The selected icons point into the lists, and removing entries moves the others. preRefresh
        // remembers which icons they are, and refresh finds them again.
        s_moreIconsPreRefresh();
        purgeBogusMoreIconsXuhdEntries();
        s_origMoreIconsRefresh();
    }
}

$on_game(TexturesLoaded) {
    // Safety net: More Icons may finish a pack scan without calling refreshIcons.
    extra_high_internal::purgeMoreIconsXuhdEntries();
}

// More Icons hooks GameManager::sheetNameForIcon for id > 0 and converts relative "icons/<name>"
// into an absolute "<Resources>/icons/<name>-uhd" path (via skipSuffix=true lookup + "-uhd" splice),
// which bypasses relative -xuhd search-path resolution in BOTH AsyncLoad (Globed PreloadManager)
// and vanilla GameManager::loadIcon! Wrapping sheetNameForIcon at Priority::Early lets us upgrade
// vanilla Resources/icons/*-uhd paths to the winning validated -xuhd icon pair across search paths.
//
// $modify classes are global types, so this must not share its name with the GameManager $modify in
// VideoOptionsHooks.cpp: the linker would keep only one of them and silently drop the other's hooks.
class $modify(ExtraHighIconSheetGameManager, GameManager) {
    static void onModify(auto& self) {
        if (!self.setHookPriority("GameManager::sheetNameForIcon", Priority::Early)) {
            log::warn("[ExtraHigh] Failed to set hook priority for GameManager::sheetNameForIcon");
        }
    }

    std::string sheetNameForIcon(int id, int type) {
        std::string ret = GameManager::sheetNameForIcon(id, type);
        auto& mgr = ExtraHighManager::get();
        if (!mgr.isExtraHighActiveForScaling() || !mgr.isMainThread() || ret.empty()) {
            return ret;
        }
        // Icon preloaders pass this path on to Async Load API, which would not halve the frames.
        if (s_asyncInteropUnavailable) return ret;

        auto* fu = CCFileUtils::sharedFileUtils();
        if (!fu) return ret;

        if (!fu->isAbsolutePath(ret)) {
            return ret;
        }

        // Only upgrade absolute paths ending in "-uhd" that point into vanilla Resources/icons/.
        // Custom pack icons returned by More Icons are left untouched.
        std::string_view retView(ret);
        if (retView.size() <= 4) return ret;
        std::string_view suffix = retView.substr(retView.size() - 4);
        bool endsWithUhd =
            suffix[0] == '-' &&
            (suffix[1] == 'u' || suffix[1] == 'U') &&
            (suffix[2] == 'h' || suffix[2] == 'H') &&
            (suffix[3] == 'd' || suffix[3] == 'D');
        if (!endsWithUhd) return ret;

        std::string dir = ExtraHighManager::directoryPart(ret);
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
            dir.pop_back();
        }
        std::string_view dirLeaf = ExtraHighManager::filenamePart(dir);
        bool isIconsSubdir =
            dirLeaf.size() == 5 &&
            (dirLeaf[0] == 'i' || dirLeaf[0] == 'I') &&
            (dirLeaf[1] == 'c' || dirLeaf[1] == 'C') &&
            (dirLeaf[2] == 'o' || dirLeaf[2] == 'O') &&
            (dirLeaf[3] == 'n' || dirLeaf[3] == 'N') &&
            (dirLeaf[4] == 's' || dirLeaf[4] == 'S');
        if (!isIconsSubdir) return ret;

        std::string parentDir = ExtraHighManager::directoryPart(dir);
        if (!ExtraHighManager::isVanillaResourceSearchPath(parentDir, fu->m_strDefaultResRootPath)) {
            return ret;
        }

        std::string_view fileLeaf = ExtraHighManager::filenamePart(ret);
        if (fileLeaf.size() <= 4) return ret;
        std::string plainLeaf(fileLeaf.substr(0, fileLeaf.size() - 4)); // strip "-uhd"
        std::string relPlist = "icons/" + plainLeaf + ".plist";

        // Resolve via FileUtilsHooks: enforces strict per-search-path priority, atomic plist+png
        // pairing, and GPU texture-size fit checks.
        std::string resolvedPlist = fu->fullPathForFilename(relPlist.c_str(), false);
        if (ExtraHighManager::isXuhdPath(resolvedPlist) && resolvedPlist.size() > 6) {
            std::string xuhdStem = resolvedPlist.substr(0, resolvedPlist.size() - 6); // strip ".plist"
            std::string xuhdPng = xuhdStem + ".png";
            if (fu->isFileExist(xuhdPng) && mgr.isTextureUsableForXuhd(xuhdPng)) {
                return xuhdStem;
            }
        }

        return ret;
    }
};
