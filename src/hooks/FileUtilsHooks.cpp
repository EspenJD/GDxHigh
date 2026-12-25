#include "ExtraHighManager.hpp"
#include "image/TexturePredecoder.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCFileUtils.hpp>

#include <array>
#include <string>
#include <string_view>
#include <vector>

using namespace geode::prelude;

namespace {
    thread_local bool s_inFullPathLookup = false;

    struct ScopedLookupGuard {
        bool prev;
        ScopedLookupGuard() : prev(s_inFullPathLookup) { s_inFullPathLookup = true; }
        ~ScopedLookupGuard() { s_inFullPathLookup = prev; }
    };

    constexpr std::array<std::string_view, 4> kFallbackImageExtensions = {
        ".png", ".webp", ".jpg", ".jpeg"
    };

    template <typename ProbeFn>
    bool searchPathHasOwnDescriptorImpl(
        std::string_view assetName,
        std::string const& searchPath,
        ProbeFn&& probeInSearchPath
    ) {
        std::string plainBase = ExtraHighManager::stripQualitySuffix(assetName);
        if (plainBase.empty()) return false;

        constexpr std::array<std::string_view, 2> kDescExts = { ".plist", ".fnt" };
        for (auto ext : kDescExts) {
            std::string descPlain = ExtraHighManager::replaceExtension(plainBase, ext);
            std::string descXuhd = ExtraHighManager::makeXuhdFilename(descPlain);
            std::string descUhd = ExtraHighManager::makeUhdFilename(descPlain);
            std::string descHd = ExtraHighManager::makeHdFilename(descPlain);

            if (!descXuhd.empty() && !probeInSearchPath(descXuhd, searchPath).empty()) return true;
            if (!descUhd.empty() && !probeInSearchPath(descUhd, searchPath).empty()) return true;
            if (!descHd.empty() && !probeInSearchPath(descHd, searchPath).empty()) return true;
            if (!descPlain.empty() && !probeInSearchPath(descPlain, searchPath).empty()) return true;
        }
        return false;
    }

    // Resolves an image candidate across search paths respecting strict per-search-path quality
    // precedence (-xuhd -> -uhd -> -hd -> plain) before descending to lower-priority search paths.
    template <typename ProbeFn>
    std::string resolveImageAcrossSearchPathsImpl(
        std::string const& requestedImage,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        ProbeFn&& probeInSearchPath,
        bool& outWasLimitUnknown
    ) {
        outWasLimitUnknown = false;
        auto& mgr = ExtraHighManager::get();

        std::string xuhdCand = ExtraHighManager::makeXuhdFilename(requestedImage);
        std::string uhdCand = ExtraHighManager::makeUhdFilename(requestedImage);
        std::string hdCand = ExtraHighManager::makeHdFilename(requestedImage);
        std::string plainCand = ExtraHighManager::stripQualitySuffix(requestedImage);

        for (auto const& sp : orderedSearchPaths) {
            if (!xuhdCand.empty()) {
                if (std::string found = probeInSearchPath(xuhdCand, sp.path); !found.empty()) {
                    auto status = mgr.evaluateTextureGpuFit(found);
                    if (status == ExtraHighManager::GpuFitStatus::Fits ||
                        status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                        if (status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                            outWasLimitUnknown = true;
                        }
                        return found;
                    }
                }
            }

            if (sp.isExtraApiPath) {
                continue;
            }

            if (!uhdCand.empty()) {
                if (std::string found = probeInSearchPath(uhdCand, sp.path); !found.empty()) {
                    return found;
                }
            }
            if (!hdCand.empty()) {
                if (std::string found = probeInSearchPath(hdCand, sp.path); !found.empty()) {
                    return found;
                }
            }
            if (!plainCand.empty()) {
                if (std::string found = probeInSearchPath(plainCand, sp.path); !found.empty()) {
                    return found;
                }
            }
        }

        return {};
    }

    // Resolves a PNG-only override in higher-priority packs for a vanilla Resources/ -uhd image.
    // Packs that ship their own .plist or .fnt descriptor for that stem are skipped so partial
    // packs never hijack vanilla's texture during stacked sheet or font loading!
    template <typename ProbeFn>
    std::string resolvePngOnlyOverrideForVanillaTextureImpl(
        CCFileUtils* fu,
        std::string const& vanillaAbsTexturePath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        ProbeFn&& probeInSearchPath,
        bool& outWasLimitUnknown
    ) {
        outWasLimitUnknown = false;
        auto& mgr = ExtraHighManager::get();

        std::string baseName(ExtraHighManager::filenamePart(vanillaAbsTexturePath));
        std::string xuhdBase = ExtraHighManager::makeXuhdFilename(baseName);
        std::string uhdBase = ExtraHighManager::makeUhdFilename(baseName);
        std::string hdBase = ExtraHighManager::makeHdFilename(baseName);
        std::string plainBase = ExtraHighManager::stripQualitySuffix(baseName);

        for (auto const& sp : orderedSearchPaths) {
            if (!sp.isExtraApiPath &&
                ExtraHighManager::isVanillaResourceSearchPath(sp.path, fu->m_strDefaultResRootPath)) {
                break;
            }

            // Skip packs that own a .plist/.fnt descriptor for this asset stem so they only
            // pair their image with their own descriptor, never hijacking vanilla's descriptor!
            if (!sp.isExtraApiPath &&
                searchPathHasOwnDescriptorImpl(baseName, sp.path, probeInSearchPath)) {
                continue;
            }

            if (!xuhdBase.empty()) {
                if (std::string foundX = probeInSearchPath(xuhdBase, sp.path); !foundX.empty()) {
                    auto status = mgr.evaluateTextureGpuFit(foundX);
                    if (status == ExtraHighManager::GpuFitStatus::Fits ||
                        status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                        if (status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                            outWasLimitUnknown = true;
                        }
                        return foundX;
                    }
                }
            }

            if (sp.isExtraApiPath) {
                continue;
            }

            // Higher-priority PNG-only pack providing -uhd / -hd / plain stops lower packs' -xuhd.
            if (!uhdBase.empty()) {
                if (std::string foundU = probeInSearchPath(uhdBase, sp.path); !foundU.empty()) {
                    return foundU;
                }
            }
            if (!hdBase.empty()) {
                if (std::string foundH = probeInSearchPath(hdBase, sp.path); !foundH.empty()) {
                    return foundH;
                }
            }
            if (!plainBase.empty()) {
                if (std::string foundP = probeInSearchPath(plainBase, sp.path); !foundP.empty()) {
                    return foundP;
                }
            }
        }

        return {};
    }

    // Evaluates the actual winning texture for a -xuhd descriptor (preserving relative
    // subdirectories!) and confirms it is a valid, usable -xuhd image.
    template <typename ProbeFn>
    std::string resolvePairedXuhdTextureForDescriptorImpl(
        CCFileUtils* fu,
        std::string const& descriptorPath,
        std::string const& referencedTexName,
        bool allowSiblingStemFallback,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        ProbeFn&& probeInSearchPath,
        bool& outWasLimitUnknown
    ) {
        outWasLimitUnknown = false;
        auto& mgr = ExtraHighManager::get();
        std::string descDir = ExtraHighManager::directoryPart(descriptorPath);
        bool descInVanillaRes = ExtraHighManager::isVanillaResourceSearchPath(
            descDir,
            fu->m_strDefaultResRootPath
        );

        auto checkWinningXuhdImage = [&](std::string const& candidatePath) -> bool {
            if (candidatePath.empty() || !ExtraHighManager::isXuhdPath(candidatePath)) {
                return false;
            }
            auto status = mgr.evaluateTextureGpuFit(candidatePath);
            if (status == ExtraHighManager::GpuFitStatus::Fits) {
                return true;
            }
            if (status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                outWasLimitUnknown = true;
                return true;
            }
            return false;
        };

        if (!referencedTexName.empty()) {
            // Preserve relative subdirectories (never strip directory components!).
            std::string relInDir = ExtraHighManager::joinRelativeToDir(descDir, referencedTexName);
            std::string xuhdInDir = ExtraHighManager::makeXuhdFilename(relInDir);

            // 1. For a descriptor in a pack/non-vanilla directory: Cocos's fullPathFromRelativeFile
            //    resolves relative to descriptor's directory first.
            if (!descInVanillaRes) {
                if (!xuhdInDir.empty() && fu->isFileExist(xuhdInDir)) {
                    return checkWinningXuhdImage(xuhdInDir) ? xuhdInDir : std::string{};
                }
                if (!relInDir.empty() && !ExtraHighManager::isXuhdPath(relInDir) &&
                    fu->isFileExist(relInDir)) {
                    // Descriptor's own folder contains only a 1x texture for this ref -> mismatch!
                    return {};
                }
            }

            // 2. For vanilla Resources/ (where higher-priority packs can override the texture) OR
            //    when the texture is not beside the descriptor: validate against the actual winning
            //    texture returned across search paths!
            std::string winning = resolveImageAcrossSearchPathsImpl(
                referencedTexName,
                orderedSearchPaths,
                probeInSearchPath,
                outWasLimitUnknown
            );
            if (checkWinningXuhdImage(winning)) {
                return winning;
            }

            // Only if search paths had NO winner at all, check exact vanilla sibling.
            if (descInVanillaRes && winning.empty() && !xuhdInDir.empty() && fu->isFileExist(xuhdInDir)) {
                return checkWinningXuhdImage(xuhdInDir) ? xuhdInDir : std::string{};
            }
            return {};
        }

        // Only allowed when a plist genuinely omitted metadata.textureFileName (not on ParseError).
        if (allowSiblingStemFallback) {
            for (auto ext : kFallbackImageExtensions) {
                std::string sibling = ExtraHighManager::replaceExtension(descriptorPath, ext);
                if (fu->isFileExist(sibling)) {
                    return checkWinningXuhdImage(sibling) ? sibling : std::string{};
                }
            }
        }

        return {};
    }

    // Reads a -xuhd.plist / -xuhd.fnt and pairs it with its -xuhd texture. Returns an empty string if
    // the descriptor must not be used. Results are cached per reload (main thread only).
    template <typename ProbeFn>
    std::string resolvePairedXuhdTextureCached(
        CCFileUtils* fu,
        std::string const& descriptorPath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        ProbeFn&& probeInSearchPath,
        bool& outWasLimitUnknown
    ) {
        outWasLimitUnknown = false;
        auto& mgr = ExtraHighManager::get();
        size_t const searchPathHash = ExtraHighManager::hashSearchPaths(orderedSearchPaths);
        if (auto cached = mgr.findDescriptorPairing(descriptorPath, searchPathHash)) {
            return std::move(*cached);
        }
        uint64_t const epoch = mgr.descriptorCacheEpoch();

        std::string paired;
        if (ExtraHighManager::isPlistExtension(descriptorPath)) {
            auto meta = ExtraHighManager::extractPlistTextureFileName(descriptorPath);
            if (meta.status == ExtraHighManager::PlistTexMetaStatus::ParseError) {
                log::warn(
                    "[ExtraHigh] Failed to parse metadata of -xuhd plist '{}'; falling back",
                    descriptorPath
                );
            } else {
                paired = resolvePairedXuhdTextureForDescriptorImpl(
                    fu, descriptorPath, meta.textureFileName,
                    meta.status == ExtraHighManager::PlistTexMetaStatus::Absent,
                    orderedSearchPaths, probeInSearchPath, outWasLimitUnknown
                );
                if (paired.empty()) {
                    log::warn(
                        "[ExtraHigh] Rejecting -xuhd plist '{}' (missing, mismatched, or oversized paired -xuhd texture); falling back",
                        descriptorPath
                    );
                } else {
                    mgr.rememberXuhdPlistContents(meta);
                }
            }
        } else {
            paired = resolvePairedXuhdTextureForDescriptorImpl(
                fu, descriptorPath, ExtraHighManager::extractFntPageFileName(descriptorPath), false,
                orderedSearchPaths, probeInSearchPath, outWasLimitUnknown
            );
            if (paired.empty()) {
                log::warn(
                    "[ExtraHigh] Rejecting -xuhd font '{}' (missing, mismatched, or oversized paired -xuhd atlas); falling back",
                    descriptorPath
                );
            }
        }

        // A texture accepted before the GPU limit is known has to be checked again later.
        if (!outWasLimitUnknown) {
            mgr.storeDescriptorPairing(descriptorPath, searchPathHash, paired, epoch);
        }
        return paired;
    }

    std::string resolveAbsoluteNonXuhdFallback(CCFileUtils* fu, std::string const& absPath) {
        std::string uhd = ExtraHighManager::makeUhdFilename(absPath);
        if (!uhd.empty() && uhd != absPath && fu->isFileExist(uhd)) {
            return uhd;
        }
        std::string hd = ExtraHighManager::makeHdFilename(absPath);
        if (!hd.empty() && hd != absPath && fu->isFileExist(hd)) {
            return hd;
        }
        std::string plain = ExtraHighManager::stripQualitySuffix(absPath);
        if (!plain.empty() && plain != absPath && fu->isFileExist(plain)) {
            return plain;
        }
        return {};
    }
}

namespace {
    // Everything GD loads between starting up and showing the main menu, in that order (2.2091).
    // Icons and death effects are missing on purpose: they are loaded in parallel already.
    constexpr std::array kStartupTextures = {
        "GJ_LaunchSheet.png", "game_bg_01_001.png", "goldFont.png", "slidergroove.png", "sliderBar.png",
        "GJ_GameSheet.png", "GJ_GameSheet02.png", "GJ_GameSheet03.png", "GJ_GameSheetEditor.png",
        "GJ_GameSheet04.png", "GJ_GameSheetGlow.png", "FireSheet_01.png", "GJ_ShopSheet.png",
        "smallDot.png", "square02_001.png", "GJ_ParticleSheet.png", "PixelSheet_01.png",
        "CCControlColourPickerSpriteSheet.png", "GJ_gradientBG.png", "edit_barBG_001.png",
        "GJ_button_01.png", "slidergroove2.png", "sliderBar2.png", "GJ_square01.png", "GJ_square02.png",
        "GJ_square03.png", "GJ_square04.png", "GJ_square05.png", "gravityLine_001.png", "chatFont.png",
        "bigFont.png", "groundSquare_01_001.png", "fireBoost_001.png", "square.png", "streak_01_001.png"
    };
}

class $modify(ExtraHighFileUtils, CCFileUtils) {
    static void onModify(auto& self) {
        if (!self.setHookPriority("cocos2d::CCFileUtils::fullPathForFilename", Priority::Late)) {
            log::warn("[ExtraHigh] Failed to set hook priority for CCFileUtils::fullPathForFilename");
        }
    }

    std::string probeInSingleSearchPath(std::string const& candidateName, std::string const& searchPath) {
        auto const& resOrder = this->m_searchResolutionsOrderArray;
        if (resOrder.empty()) {
            return this->getPathForFilename(candidateName, "", searchPath);
        }
        for (auto const& resDir : resOrder) {
            auto found = this->getPathForFilename(candidateName, resDir, searchPath);
            if (!found.empty()) return found;
        }
        return {};
    }

    void purgeCachedEntries() {
        ExtraHighManager::get().clearGpuFitCache();
        CCFileUtils::purgeCachedEntries();
    }

    std::string fullPathForFilename(char const* pszFileName, bool skipSuffix) {
        using namespace std::string_view_literals;

        auto& mgr = ExtraHighManager::get();
        if (!pszFileName || pszFileName[0] == '\0' || s_inFullPathLookup) {
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        // Background worker threads must NEVER touch non-thread-safe Cocos containers
        // (m_fullPathCache, m_searchPathArray). Already-resolved absolute paths return directly.
        if (!mgr.isMainThread()) {
            std::string pathStr(pszFileName);
            if (this->isAbsolutePath(pathStr)) {
                return pathStr;
            }
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        if (ExtraHighManager::isXuhdResolutionBypassed() || !mgr.isExtraHighEnabled()) {
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        std::string_view inputView(pszFileName);
        if (inputView == "cc_2x2_white_image"sv ||
            !ExtraHighManager::isSupportedAssetExtension(inputView)) {
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        // Extra High runs on top of High (4.0f) content scale factor.
        if (auto* director = CCDirector::sharedDirector()) {
            float csf = director->getContentScaleFactor();
            mgr.updateCachedBaseScaleFactor(csf);
            if (csf < 3.5f) {
                return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
            }
        }

        bool const inputIsXuhd = ExtraHighManager::isXuhdPath(inputView);
        bool const inputIsUhd = ExtraHighManager::hasUhdSuffix(inputView);
        bool const inputIsHd = ExtraHighManager::hasHdSuffix(inputView);

        if (inputIsHd) {
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        ScopedLookupGuard guard;
        std::string inputStr(inputView);
        auto probeFn = [this](std::string const& name, std::string const& searchPath) {
            return this->probeInSingleSearchPath(name, searchPath);
        };

        // Strict skipSuffix == true semantics: resolve exact path directly without reading
        // or writing shared m_fullPathCache, and never rewrite non-xuhd filenames!
        if (skipSuffix && !inputIsXuhd) {
            if (this->isAbsolutePath(inputStr)) {
                return inputStr;
            }
            std::string newFilename = this->getNewFilename(pszFileName);
            for (auto const& sp : this->m_searchPathArray) {
                if (std::string found = probeFn(newFilename, sp); !found.empty()) {
                    return found;
                }
            }
            return CCFileUtils::fullPathForFilename(pszFileName, true);
        }

        auto validateXuhdCandidate = [&](
            std::string const& candidatePath,
            std::vector<ExtraHighManager::SearchCandidate> const& ordered,
            bool& outLimitUnknown
        ) -> bool {
            outLimitUnknown = false;
            if (ExtraHighManager::isImageExtension(candidatePath)) {
                auto status = mgr.evaluateTextureGpuFit(candidatePath);
                if (status == ExtraHighManager::GpuFitStatus::Fits) return true;
                if (status == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                    outLimitUnknown = true;
                    return true;
                }
                return false;
            }
            if (ExtraHighManager::isPlistExtension(candidatePath) ||
                ExtraHighManager::isFntExtension(candidatePath)) {
                return !resolvePairedXuhdTextureCached(
                    this, candidatePath, ordered, probeFn, outLimitUnknown
                ).empty();
            }
            return true;
        };

        // --- Absolute path handling ---
        if (this->isAbsolutePath(inputStr)) {
            // NEVER rewrite non-xuhd absolute .plist or .fnt paths! Descriptor selection must
            // stay coordinated inside CCSpriteFrameCache / BMFont / FontObject hooks.
            if (!inputIsXuhd &&
                (ExtraHighManager::isPlistExtension(inputStr) || ExtraHighManager::isFntExtension(inputStr))) {
                return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
            }

            if (inputIsXuhd) {
                auto ordered = mgr.buildOrderedSearchPaths(this);
                bool limitUnknown = false;
                if (this->isFileExist(inputStr) &&
                    validateXuhdCandidate(inputStr, ordered, limitUnknown)) {
                    return inputStr;
                }
                // Rejected or missing explicit -xuhd absolute path: fall back cleanly.
                if (std::string siblingFb = resolveAbsoluteNonXuhdFallback(this, inputStr); !siblingFb.empty()) {
                    return siblingFb;
                }
                std::string baseStem = ExtraHighManager::stripQualitySuffix(
                    ExtraHighManager::filenamePart(inputStr)
                );
                std::string uhdBase = ExtraHighManager::makeUhdFilename(baseStem);
                std::string hdBase = ExtraHighManager::makeHdFilename(baseStem);
                for (auto const& sp : ordered) {
                    if (sp.isExtraApiPath) continue;
                    if (!uhdBase.empty()) {
                        if (auto f = probeFn(uhdBase, sp.path); !f.empty()) return f;
                    }
                    if (!hdBase.empty()) {
                        if (auto f = probeFn(hdBase, sp.path); !f.empty()) return f;
                    }
                    if (!baseStem.empty()) {
                        if (auto f = probeFn(baseStem, sp.path); !f.empty()) return f;
                    }
                }
                std::string nonXuhdReq = ExtraHighManager::stripXuhdToUhd(inputStr);
                return CCFileUtils::fullPathForFilename(nonXuhdReq.c_str(), skipSuffix);
            }

            // Absolute -uhd image path (e.g. font/sheet texture from fullPathFromRelativeFile)
            if (inputIsUhd && !skipSuffix && ExtraHighManager::isImageExtension(inputStr)) {
                auto ordered = mgr.buildOrderedSearchPaths(this);
                std::string dirPart = ExtraHighManager::directoryPart(inputStr);
                bool inVanillaRes = ExtraHighManager::isVanillaResourceSearchPath(
                    dirPart,
                    this->m_strDefaultResRootPath
                );

                // If pointing into vanilla Resources/, allow ONLY PNG-only higher-priority packs
                // (packs that do NOT ship their own .plist/.fnt for this stem!) to override it.
                if (inVanillaRes) {
                    bool limitUnknown = false;
                    if (std::string pngOnly = resolvePngOnlyOverrideForVanillaTextureImpl(
                            this, inputStr, ordered, probeFn, limitUnknown);
                        !pngOnly.empty()) {
                        if (mgr.isLoggingEnabled()) {
                            log::info("[ExtraHigh] Resolved vanilla-relative '{}' -> PNG-only pack '{}'", inputStr, pngOnly);
                        }
                        return pngOnly;
                    }
                }

                // Same-directory sibling -xuhd image upgrade (<dir>/X-uhd.png -> <dir>/X-xuhd.png)
                std::string siblingXuhd = ExtraHighManager::makeXuhdFilename(inputStr);
                if (!siblingXuhd.empty() && this->isFileExist(siblingXuhd)) {
                    bool limitUnknown = false;
                    if (validateXuhdCandidate(siblingXuhd, ordered, limitUnknown)) {
                        if (mgr.isLoggingEnabled()) {
                            log::info("[ExtraHigh] Resolved absolute '{}' -> '{}'", inputStr, siblingXuhd);
                        }
                        return siblingXuhd;
                    }
                }
            }

            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        // --- Relative path handling ---
        if (!skipSuffix) {
            auto cacheIt = this->m_fullPathCache.find(inputStr);
            if (cacheIt != this->m_fullPathCache.end()) {
                std::string const& cached = cacheIt->second;
                if (!ExtraHighManager::isXuhdPath(cached)) {
                    return cached;
                }
                auto ordered = mgr.buildOrderedSearchPaths(this);
                bool limitUnknown = false;
                if (this->isFileExist(cached) &&
                    validateXuhdCandidate(cached, ordered, limitUnknown)) {
                    return cached;
                }
                this->m_fullPathCache.erase(cacheIt);
            }
        }

        std::string newFilename = this->getNewFilename(pszFileName);
        if (!ExtraHighManager::isSupportedAssetExtension(newFilename) ||
            ExtraHighManager::hasHdSuffix(newFilename)) {
            return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
        }

        std::string xuhdCandidate = ExtraHighManager::makeXuhdFilename(newFilename);
        std::string uhdCandidate = ExtraHighManager::makeUhdFilename(newFilename);
        std::string hdCandidate = ExtraHighManager::makeHdFilename(newFilename);
        std::string plainCandidate = ExtraHighManager::stripQualitySuffix(newFilename);

        auto orderedSearchPaths = mgr.buildOrderedSearchPaths(this);

        // Strict per-search-path quality order (-xuhd -> -uhd -> -hd -> plain)
        for (auto const& sp : orderedSearchPaths) {
            if (!xuhdCandidate.empty()) {
                if (std::string foundXuhd = probeFn(xuhdCandidate, sp.path); !foundXuhd.empty()) {
                    bool limitUnknown = false;
                    if (validateXuhdCandidate(foundXuhd, orderedSearchPaths, limitUnknown)) {
                        if (!skipSuffix && !limitUnknown) {
                            this->m_fullPathCache[inputStr] = foundXuhd;
                        }
                        if (mgr.isLoggingEnabled()) {
                            log::info("[ExtraHigh] Resolved '{}' -> '{}'", inputStr, foundXuhd);
                        }
                        return foundXuhd;
                    }
                }
            }

            if (sp.isExtraApiPath) {
                continue;
            }

            if (!uhdCandidate.empty()) {
                if (std::string foundUhd = probeFn(uhdCandidate, sp.path); !foundUhd.empty()) {
                    if (!skipSuffix) {
                        this->m_fullPathCache[inputStr] = foundUhd;
                    }
                    if (mgr.isLoggingEnabled()) {
                        log::info("[ExtraHigh] Fallback '{}' -> '{}' (-uhd)", inputStr, foundUhd);
                    }
                    return foundUhd;
                }
            }

            if (!hdCandidate.empty()) {
                if (std::string foundHd = probeFn(hdCandidate, sp.path); !foundHd.empty()) {
                    if (!skipSuffix) {
                        this->m_fullPathCache[inputStr] = foundHd;
                    }
                    return foundHd;
                }
            }

            if (!plainCandidate.empty()) {
                if (std::string foundPlain = probeFn(plainCandidate, sp.path); !foundPlain.empty()) {
                    if (!skipSuffix) {
                        this->m_fullPathCache[inputStr] = foundPlain;
                    }
                    return foundPlain;
                }
            }
        }

        // Never return a rejected explicit -xuhd request back to Cocos!
        if (inputIsXuhd && !uhdCandidate.empty()) {
            return CCFileUtils::fullPathForFilename(uhdCandidate.c_str(), skipSuffix);
        }

        return CCFileUtils::fullPathForFilename(pszFileName, skipSuffix);
    }
};

namespace extra_high_internal {
    std::string findFileInSearchPath(
        CCFileUtils* fu,
        std::string const& candidateName,
        std::string const& searchPath
    ) {
        if (!fu || candidateName.empty()) return {};
        return static_cast<ExtraHighFileUtils*>(fu)->probeInSingleSearchPath(candidateName, searchPath);
    }

    bool searchPathHasOwnDescriptorForAsset(
        CCFileUtils* fu,
        std::string_view assetName,
        std::string const& searchPath
    ) {
        if (!fu || assetName.empty()) return false;
        auto probeFn = [fu](std::string const& name, std::string const& sp) {
            return static_cast<ExtraHighFileUtils*>(fu)->probeInSingleSearchPath(name, sp);
        };
        return searchPathHasOwnDescriptorImpl(assetName, searchPath, probeFn);
    }

    std::string resolvePngOnlyOverrideForVanillaTexture(
        CCFileUtils* fu,
        std::string const& vanillaAbsTexturePath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    ) {
        if (!fu || vanillaAbsTexturePath.empty()) {
            outWasLimitUnknown = false;
            return {};
        }
        auto probeFn = [fu](std::string const& name, std::string const& sp) {
            return static_cast<ExtraHighFileUtils*>(fu)->probeInSingleSearchPath(name, sp);
        };
        return resolvePngOnlyOverrideForVanillaTextureImpl(
            fu, vanillaAbsTexturePath, orderedSearchPaths, probeFn, outWasLimitUnknown
        );
    }

    std::string resolvePairedXuhdTextureForPlist(
        CCFileUtils* fu,
        std::string const& foundPlistPath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    ) {
        if (!fu || foundPlistPath.empty()) {
            outWasLimitUnknown = false;
            return {};
        }
        auto probeFn = [fu](std::string const& name, std::string const& sp) {
            return static_cast<ExtraHighFileUtils*>(fu)->probeInSingleSearchPath(name, sp);
        };
        return resolvePairedXuhdTextureCached(
            fu, foundPlistPath, orderedSearchPaths, probeFn, outWasLimitUnknown
        );
    }

    std::string resolvePairedXuhdTextureForFnt(
        CCFileUtils* fu,
        std::string const& foundFntPath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    ) {
        if (!fu || foundFntPath.empty()) {
            outWasLimitUnknown = false;
            return {};
        }
        auto probeFn = [fu](std::string const& name, std::string const& sp) {
            return static_cast<ExtraHighFileUtils*>(fu)->probeInSingleSearchPath(name, sp);
        };
        return resolvePairedXuhdTextureCached(
            fu, foundFntPath, orderedSearchPaths, probeFn, outWasLimitUnknown
        );
    }

    bool resolveValidatedXuhdFont(
        CCFileUtils* fu,
        char const* fntFile,
        std::string& outResolvedFnt,
        std::string& outValidatedAtlas,
        bool& outWasLimitUnknown
    ) {
        outResolvedFnt.clear();
        outValidatedAtlas.clear();
        outWasLimitUnknown = false;

        auto& mgr = ExtraHighManager::get();
        if (!fu || !fntFile || fntFile[0] == '\0' || !mgr.isExtraHighActiveForScaling()) {
            return false;
        }

        outResolvedFnt = fu->fullPathForFilename(fntFile, false);
        if (!ExtraHighManager::isXuhdPath(outResolvedFnt)) {
            return false;
        }

        auto ordered = mgr.buildOrderedSearchPaths(fu);
        outValidatedAtlas = resolvePairedXuhdTextureForFnt(
            fu, outResolvedFnt, ordered, outWasLimitUnknown
        );
        return !outValidatedAtlas.empty();
    }

    void startPredecodingStartupTextures() {
        auto& mgr = ExtraHighManager::get();
        auto* fu = CCFileUtils::sharedFileUtils();
        if (!fu || !mgr.isExtraHighEnabled()) {
            TexturePredecoder::get().stop();
            return;
        }

        // Only a guess at what fullPathForFilename and the stacked spritesheet pass will settle on:
        // neither can run before the content scale factor and the GPU limits are known.
        auto const searchPaths = mgr.buildOrderedSearchPaths(fu);
        std::vector<std::string> paths;
        for (char const* name : kStartupTextures) {
            std::string const xuhdName = ExtraHighManager::makeXuhdFilename(name);
            for (auto const& sp : searchPaths) {
                if (std::string found = findFileInSearchPath(fu, xuhdName, sp.path); !found.empty()) {
                    paths.push_back(std::move(found));
                    break;
                }
            }
        }
        TexturePredecoder::get().start(std::move(paths));
    }

    bool hasAnyUsableXuhdPlist(
        CCFileUtils* fu,
        std::string const& pszPlist,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths
    ) {
        if (!fu || pszPlist.empty()) return false;
        std::string xuhdCand = ExtraHighManager::makeXuhdFilename(pszPlist);
        if (xuhdCand.empty()) return false;

        for (auto const& sp : orderedSearchPaths) {
            std::string found = findFileInSearchPath(fu, xuhdCand, sp.path);
            if (!found.empty()) {
                bool limitUnknown = false;
                if (!resolvePairedXuhdTextureForPlist(fu, found, orderedSearchPaths, limitUnknown).empty()) {
                    return true;
                }
            }
        }
        return false;
    }
}
