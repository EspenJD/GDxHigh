#include "ExtraHighManager.hpp"
#include "image/TexturePredecoder.hpp"
#include "image/XuhdMipmaps.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCBMFontConfiguration.hpp>
#include <Geode/modify/CCDictionary.hpp>
#include <Geode/modify/CCImage.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/modify/CCTexture2D.hpp>
#include <Geode/modify/CCTextureCache.hpp>
#include <Geode/modify/FontObject.hpp>
#include <Geode/modify/GameManager.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace {
    thread_local std::vector<bool> s_loadingXuhdPlistStack;
    thread_local std::unordered_set<std::string> s_loadingStackedPlists;
    thread_local int s_inTexInitWithImageDepth = 0;
    thread_local int s_inImageFileInitDepth = 0;
    thread_local int s_exactFileImageDepth = 0;
    thread_local int s_inBMFontCreateDepth = 0;
    thread_local bool s_loadingXuhdTexture = false; // Inside CCTexture2D::initWithImage
    thread_local int s_unloadingIconDepth = 0;      // Inside GameManager::unloadIcon

    // Death effects whose sprite frames were removed together with their texture (main thread only).
    std::unordered_set<int> s_releasedDeathEffects;

    struct ScopedXuhdPlistFlag {
        explicit ScopedXuhdPlistFlag(bool isXuhd) {
            s_loadingXuhdPlistStack.push_back(isXuhd);
        }
        ~ScopedXuhdPlistFlag() {
            if (!s_loadingXuhdPlistStack.empty()) {
                s_loadingXuhdPlistStack.pop_back();
            }
        }
    };

    struct ScopedIntIncrement {
        int& ref;
        explicit ScopedIntIncrement(int& r) : ref(r) { ++ref; }
        ~ScopedIntIncrement() { --ref; }
    };

    struct ScopedStackedPlistGuard {
        std::string key;
        bool active = false;
        explicit ScopedStackedPlistGuard(std::string const& k) : key(k) {
            active = s_loadingStackedPlists.insert(key).second;
        }
        ~ScopedStackedPlistGuard() {
            if (active) {
                s_loadingStackedPlists.erase(key);
            }
        }
    };

    bool isCurrentPlistXuhd() {
        return !s_loadingXuhdPlistStack.empty() && s_loadingXuhdPlistStack.back();
    }

    bool resolvePlistIsXuhd(char const* pszPlist, std::string& outResolvedPath) {
        if (!pszPlist || pszPlist[0] == '\0' || !ExtraHighManager::get().isExtraHighActiveForScaling()) {
            return false;
        }
        if (auto* fu = CCFileUtils::sharedFileUtils()) {
            outResolvedPath = fu->fullPathForFilename(pszPlist, false);
            return ExtraHighManager::isXuhdPath(outResolvedPath);
        }
        return false;
    }

    void evictCachedPlistEntry(char const* pszPlist) {
        if (!pszPlist || pszPlist[0] == '\0') return;
        if (auto* fu = CCFileUtils::sharedFileUtils()) {
            fu->removeFullPath(pszPlist);
        }
        if (auto* cm = CCContentManager::sharedManager()) {
            if (cm->m_pDictCache) {
                cm->m_pDictCache->removeObjectForKey(pszPlist);
            }
        }
    }

    // GD, Texture Loader and other mods write the same path with different slashes, and the texture cache
    // would load the file once for each spelling. Returns the key the texture is already cached under, or
    // an empty string. Other threads only get exact matches, since they cannot safely walk the cache.
    std::string findCachedTextureKey(CCTextureCache* cache, std::string const& path) {
        if (!cache || !cache->m_pTextures || path.empty()) return {};
        if (cache->m_pTextures->objectForKey(path)) return path;
        if (path.find_first_of("/\\") == std::string::npos || !ExtraHighManager::get().isMainThread()) return {};

        auto isSlash = [](char c) { return c == '/' || c == '\\'; };
        for (auto [key, texture] : CCDictionaryExt<char const*, CCObject*, false>(cache->m_pTextures)) {
            (void)texture;
            std::string_view const other(key);
            // Backwards, because most paths only differ at the end.
            if (other.size() == path.size() &&
                std::equal(other.rbegin(), other.rend(), path.rbegin(), [&](char a, char b) {
                    return a == b || (isSlash(a) && isSlash(b));
                })) {
                return std::string(other);
            }
        }
        return {};
    }

    CCTexture2D* findCachedTexture(CCTextureCache* cache, std::string const& path) {
        std::string const key = findCachedTextureKey(cache, path);
        return key.empty() ? nullptr : static_cast<CCTexture2D*>(cache->m_pTextures->objectForKey(key));
    }

    // The NN in "<prefix>NN<rest>", or 0 if the name looks different.
    int parseDeathEffectNumber(std::string_view name, std::string_view prefix, std::string_view rest) {
        if (!name.starts_with(prefix)) return 0;
        name.remove_prefix(prefix.size());
        int number = 0;
        auto const [end, error] = std::from_chars(name.data(), name.data() + name.size(), number);
        if (error != std::errc() || !name.substr(end - name.data()).starts_with(rest)) return 0;
        return number;
    }

    // Only removes GD's own frames, because More Icons can cache its frames for the same texture.
    void releaseDeathEffectFrames(int number) {
        auto* frames = CCSpriteFrameCache::sharedSpriteFrameCache();
        if (!frames || !frames->m_pSpriteFrames) return;

        std::vector<std::string> names;
        for (auto [name, frame] : CCDictionaryExt<char const*, CCObject*, false>(frames->m_pSpriteFrames)) {
            (void)frame;
            if (parseDeathEffectNumber(name, "playerExplosion_", "_") == number) names.emplace_back(name);
        }
        for (auto const& name : names) frames->m_pSpriteFrames->removeObjectForKey(name);

        if (frames->m_pLoadedFileNames) {
            // Otherwise Cocos would not load the frames again.
            frames->m_pLoadedFileNames->erase(fmt::format("PlayerExplosion_{:02}.plist", number));
        }
        s_releasedDeathEffects.insert(number);
    }

    void scaleSpriteFrameByInverse(CCSpriteFrame* frame, float mult) {
        if (!frame || mult == 1.0f || mult <= 0.0f) return;

        // setRect updates both m_obRect (points) and m_obRectInPixels (rect * csf).
        CCRect rect = frame->getRect();
        frame->setRect({
            rect.origin.x / mult,
            rect.origin.y / mult,
            rect.size.width / mult,
            rect.size.height / mult
        });

        // setOffset updates both m_obOffset (points) and m_obOffsetInPixels (offset * csf).
        CCPoint offset = frame->getOffset();
        frame->setOffset({
            offset.x / mult,
            offset.y / mult
        });

        CCSize origSize = frame->getOriginalSize();
        frame->setOriginalSize({
            origSize.width / mult,
            origSize.height / mult
        });

        CCSize origSizePx = frame->getOriginalSizeInPixels();
        frame->setOriginalSizeInPixels({
            origSizePx.width / mult,
            origSizePx.height / mult
        });
    }

    void callAddSpriteFramesWithDictionary(
        CCSpriteFrameCache* self,
        CCDictionary* dict,
        CCTexture2D* texture
    ) {
        using Fn = void(*)(CCSpriteFrameCache*, CCDictionary*, CCTexture2D*);
        static Fn fn = reinterpret_cast<Fn>(GetProcAddress(
            reinterpret_cast<HMODULE>(geode::base::getCocos()),
            "?addSpriteFramesWithDictionary@CCSpriteFrameCache@cocos2d@@AEAAXPEAVCCDictionary@2@PEAVCCTexture2D@2@@Z"
        ));
        if (fn) {
            fn(self, dict, texture);
        } else {
            log::error("[ExtraHigh] Failed to resolve CCSpriteFrameCache::addSpriteFramesWithDictionary");
        }
    }

    CCImage::EImageFormat detectCocosImageFormat(std::string_view path) {
        auto endsCI = [](std::string_view s, std::string_view suf) {
            if (s.size() < suf.size()) return false;
            size_t off = s.size() - suf.size();
            for (size_t i = 0; i < suf.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
                    std::tolower(static_cast<unsigned char>(suf[i]))) {
                    return false;
                }
            }
            return true;
        };
        if (endsCI(path, ".png")) return CCImage::kFmtPng;
        if (endsCI(path, ".jpg") || endsCI(path, ".jpeg")) return CCImage::kFmtJpg;
        if (endsCI(path, ".tif") || endsCI(path, ".tiff")) return CCImage::kFmtTiff;
        return CCImage::kFmtUnKnown;
    }

    // Deleting destructor hooks (vtable slot 1 in MSVC x64 ABI).
    using DeletingDtorTexFn = void*(*)(CCTexture2D*, unsigned int);
    using DeletingDtorImgFn = void*(*)(CCImage*, unsigned int);

    DeletingDtorTexFn s_texDeletingDtorAddr = nullptr;
    DeletingDtorImgFn s_imgDeletingDtorAddr = nullptr;

    void* hookTexture2DDeletingDtor(CCTexture2D* self, unsigned int flags) {
        if ((flags & 2u) == 0u) {
            ExtraHighManager::get().removeTexture(self);
        }
        return s_texDeletingDtorAddr(self, flags);
    }

    void* hookImageDeletingDtor(CCImage* self, unsigned int flags) {
        if ((flags & 2u) == 0u) {
            ExtraHighManager::get().removeImage(self);
        }
        return s_imgDeletingDtorAddr(self, flags);
    }

    void normalizeBMFontConfiguration(
        CCBMFontConfiguration* cfg,
        char const* FNTfile,
        bool validatedXuhdFnt,
        std::string const& resolvedFnt,
        std::string const& validatedAtlas
    ) {
        if (!cfg) return;
        auto& mgr = ExtraHighManager::get();
        if (!mgr.isExtraHighActiveForScaling()) return;

        auto* fu = CCFileUtils::sharedFileUtils();

        // Bind the exact validated -xuhd atlas path directly when loading a validated -xuhd.fnt
        // so CCBMFontConfiguration and FontObject always agree (preserving subdirectories!).
        if (validatedXuhdFnt && !validatedAtlas.empty()) {
            if (cfg->m_sAtlasName != validatedAtlas) {
                if (mgr.isLoggingEnabled()) {
                    log::info(
                        "[ExtraHigh] Bound -xuhd font atlas '{}' -> '{}'",
                        cfg->m_sAtlasName, validatedAtlas
                    );
                }
                cfg->m_sAtlasName = validatedAtlas;
            }
        } else if (fu && !cfg->m_sAtlasName.empty()) {
            // Non-xuhd .fnt (e.g. vanilla -uhd.fnt with PNG-only -xuhd.png upscale):
            // Resolve full path preserving subdirectories (never stripping directories!).
            std::string resolvedAtlas = fu->fullPathForFilename(cfg->m_sAtlasName.c_str(), false);
            if (ExtraHighManager::isXuhdPath(resolvedAtlas)) {
                if (mgr.isTextureUsableForXuhd(resolvedAtlas)) {
                    if (cfg->m_sAtlasName != resolvedAtlas) {
                        if (mgr.isLoggingEnabled()) {
                            log::info(
                                "[ExtraHigh] Redirected font atlas '{}' -> '{}'",
                                cfg->m_sAtlasName, resolvedAtlas
                            );
                        }
                        cfg->m_sAtlasName = resolvedAtlas;
                    }
                } else {
                    std::string fallbackAtlas = ExtraHighManager::stripXuhdToUhd(resolvedAtlas);
                    std::string resolvedFallback = fu->fullPathForFilename(fallbackAtlas.c_str(), false);
                    if (!resolvedFallback.empty() && !ExtraHighManager::isXuhdPath(resolvedFallback)) {
                        cfg->m_sAtlasName = resolvedFallback;
                    }
                }
            }
        }

        // Halve parsed .fnt metrics ONLY when the .fnt itself was a validated -xuhd.fnt paired
        // with a validated -xuhd atlas.
        if (validatedXuhdFnt && ExtraHighManager::isXuhdPath(cfg->m_sAtlasName)) {
            constexpr float invScale = 1.0f / ExtraHighManager::kExtraHighMultiplier;

            cfg->m_nCommonHeight = static_cast<int>(std::lround(static_cast<float>(cfg->m_nCommonHeight) * invScale));
            cfg->m_tPadding.left = static_cast<int>(std::lround(static_cast<float>(cfg->m_tPadding.left) * invScale));
            cfg->m_tPadding.top = static_cast<int>(std::lround(static_cast<float>(cfg->m_tPadding.top) * invScale));
            cfg->m_tPadding.right = static_cast<int>(std::lround(static_cast<float>(cfg->m_tPadding.right) * invScale));
            cfg->m_tPadding.bottom = static_cast<int>(std::lround(static_cast<float>(cfg->m_tPadding.bottom) * invScale));

            if (cfg->m_pFontDefDictionary) {
                tCCFontDefHashElement* curr = nullptr;
                tCCFontDefHashElement* tmp = nullptr;
                HASH_ITER(hh, cfg->m_pFontDefDictionary, curr, tmp) {
                    curr->fontDef.rect.origin.x *= invScale;
                    curr->fontDef.rect.origin.y *= invScale;
                    curr->fontDef.rect.size.width *= invScale;
                    curr->fontDef.rect.size.height *= invScale;
                    curr->fontDef.xOffset = static_cast<short>(
                        std::lround(static_cast<float>(curr->fontDef.xOffset) * invScale)
                    );
                    curr->fontDef.yOffset = static_cast<short>(
                        std::lround(static_cast<float>(curr->fontDef.yOffset) * invScale)
                    );
                    curr->fontDef.xAdvance = static_cast<short>(
                        std::lround(static_cast<float>(curr->fontDef.xAdvance) * invScale)
                    );
                }
            }

            if (cfg->m_pKerningDictionary) {
                tCCKerningHashElement* curr = nullptr;
                tCCKerningHashElement* tmp = nullptr;
                HASH_ITER(hh, cfg->m_pKerningDictionary, curr, tmp) {
                    curr->amount = static_cast<int>(std::lround(static_cast<float>(curr->amount) * invScale));
                }
            }

            if (mgr.isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Scaled -xuhd BMFont '{}' (requested '{}') metrics by 0.5x",
                    resolvedFnt,
                    FNTfile ? FNTfile : ""
                );
            }
        }
    }

    int getPlistFormat(CCDictionary* dict) {
        if (!dict) return 0;
        if (auto* meta = typeinfo_cast<CCDictionary*>(dict->objectForKey("metadata"))) {
            if (auto* fmtStr = meta->valueForKey("format")) {
                return fmtStr->intValue();
            }
        }
        return 0;
    }

    // Returns true if `dict` contributes at least one sprite frame (or format-3 alias) that is
    // not already defined by a higher-priority sheet, enabling lazy texture upload!
    bool sheetHasAnyUnloadedFramesOrAliases(
        CCSpriteFrameCache* cache,
        CCDictionary* dict,
        int format
    ) {
        if (!cache || !dict || !cache->m_pSpriteFrames) return true;
        auto* framesDict = typeinfo_cast<CCDictionary*>(dict->objectForKey("frames"));
        if (!framesDict) return false;

        for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
            if (!cache->m_pSpriteFrames->objectForKey(key)) {
                return true;
            }
            if (format == 3 && cache->m_pSpriteFramesAliases) {
                if (auto* frameDict = typeinfo_cast<CCDictionary*>(val)) {
                    if (auto* aliases = typeinfo_cast<CCArray*>(frameDict->objectForKey("aliases"))) {
                        for (auto* obj : CCArrayExt<CCString*, false>(aliases)) {
                            if (!obj) continue;
                            char const* aliasName = obj->getCString();
                            if (aliasName && aliasName[0] != '\0' &&
                                !cache->m_pSpriteFrames->objectForKey(aliasName) &&
                                !cache->m_pSpriteFramesAliases->objectForKey(aliasName)) {
                                return true;
                            }
                        }
                    }
                }
            }
        }
        return false;
    }

    // Registers format-3 frame aliases for newly inserted frames (matching Texture Loader's
    // behaviour) without overwriting higher-priority frame names or aliases.
    void registerFormat3AliasesForNewFrames(
        CCSpriteFrameCache* cache,
        CCDictionary* dict,
        std::unordered_set<std::string> const& preExistingFrameKeys
    ) {
        if (!cache || !dict || !cache->m_pSpriteFrames || !cache->m_pSpriteFramesAliases) return;
        if (getPlistFormat(dict) != 3) return;

        auto* framesDict = typeinfo_cast<CCDictionary*>(dict->objectForKey("frames"));
        if (!framesDict) return;

        for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
            if (!key || preExistingFrameKeys.contains(key)) continue;
            if (!cache->m_pSpriteFrames->objectForKey(key)) continue;

            auto* frameDict = typeinfo_cast<CCDictionary*>(val);
            if (!frameDict) continue;
            auto* aliases = typeinfo_cast<CCArray*>(frameDict->objectForKey("aliases"));
            if (!aliases) continue;

            for (auto* obj : CCArrayExt<CCString*, false>(aliases)) {
                if (!obj) continue;
                char const* aliasName = obj->getCString();
                if (!aliasName || aliasName[0] == '\0') continue;
                if (cache->m_pSpriteFrames->objectForKey(aliasName) ||
                    cache->m_pSpriteFramesAliases->objectForKey(aliasName)) {
                    continue;
                }
                cache->m_pSpriteFramesAliases->setObject(CCString::create(key), aliasName);
            }
        }
    }

    // Resolves the exact texture path for a non-xuhd plist inside the stacked pass without
    // cross-binding Pack A's plist to an unrelated Pack B's texture.
    std::string resolveExactTextureForStandardPlistInStack(
        CCFileUtils* fu,
        std::string const& foundPlistPath,
        CCDictionary* dict,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    ) {
        outWasLimitUnknown = false;
        auto& mgr = ExtraHighManager::get();

        std::string plistDir = ExtraHighManager::directoryPart(foundPlistPath);
        bool inVanillaRes = ExtraHighManager::isVanillaResourceSearchPath(
            plistDir, fu->m_strDefaultResRootPath
        );

        std::string metaTex;
        if (dict) {
            if (auto* meta = typeinfo_cast<CCDictionary*>(dict->objectForKey("metadata"))) {
                if (auto* texNameObj = meta->valueForKey("textureFileName")) {
                    char const* cstr = texNameObj->getCString();
                    if (cstr && cstr[0] != '\0') {
                        metaTex = cstr;
                    }
                }
            }
        }

        std::string sameDirBase = !metaTex.empty()
            ? ExtraHighManager::joinRelativeToDir(plistDir, metaTex)
            : ExtraHighManager::replaceExtension(foundPlistPath, ".png");

        // 1. For vanilla Resources/ fallback plist: allow higher-priority PNG-only -xuhd packs
        //    (packs that do NOT ship their own .plist/.fnt for this sheet!) to upgrade the texture.
        if (inVanillaRes && ExtraHighManager::hasUhdSuffix(sameDirBase)) {
            std::string pngOnly = extra_high_internal::resolvePngOnlyOverrideForVanillaTexture(
                fu, sameDirBase, orderedSearchPaths, outWasLimitUnknown
            );
            if (!pngOnly.empty()) {
                return pngOnly;
            }
        }

        // 2. Check same-directory sibling -xuhd upgrade (PNG-only 2x upscale inside the SAME pack)
        if (ExtraHighManager::hasUhdSuffix(sameDirBase)) {
            std::string sameDirXuhd = ExtraHighManager::makeXuhdFilename(sameDirBase);
            if (!sameDirXuhd.empty() && fu->isFileExist(sameDirXuhd)) {
                auto st = mgr.evaluateTextureGpuFit(sameDirXuhd);
                if (st == ExtraHighManager::GpuFitStatus::Fits ||
                    st == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                    if (st == ExtraHighManager::GpuFitStatus::LimitUnknown) {
                        outWasLimitUnknown = true;
                    }
                    return sameDirXuhd;
                }
            }
        }

        // 3. Same-directory exact texture referenced by this pack's own plist
        if (fu->isFileExist(sameDirBase)) {
            return sameDirBase;
        }

        // 4. Fallback sibling .png beside this plist
        std::string siblingPng = ExtraHighManager::replaceExtension(foundPlistPath, ".png");
        if (fu->isFileExist(siblingPng)) {
            return siblingPng;
        }

        return sameDirBase;
    }
}

namespace extra_high_internal {
    void installDeletingDestructorHooks() {
        HMODULE cocos = reinterpret_cast<HMODULE>(geode::base::getCocos());
        if (!cocos) {
            log::error("[ExtraHigh] Failed to obtain libcocos2d.dll handle for deleting destructor hooks");
            return;
        }

        if (!s_texDeletingDtorAddr) {
            auto** texVtable = reinterpret_cast<void**>(
                GetProcAddress(cocos, "??_7CCTexture2D@cocos2d@@6B@")
            );
            if (texVtable && texVtable[1]) {
                s_texDeletingDtorAddr = reinterpret_cast<DeletingDtorTexFn>(texVtable[1]);
                auto res = Mod::get()->hook(
                    texVtable[1],
                    &hookTexture2DDeletingDtor,
                    "cocos2d::CCTexture2D::scalar_deleting_destructor",
                    tulip::hook::TulipConvention::Default
                );
                if (!res) {
                    log::error("[ExtraHigh] Failed to hook CCTexture2D deleting destructor: {}", res.unwrapErr());
                }
            } else {
                log::error("[ExtraHigh] Failed to resolve ??_7CCTexture2D@cocos2d@@6B@[1]");
            }
        }

        if (!s_imgDeletingDtorAddr) {
            auto** imgVtable = reinterpret_cast<void**>(
                GetProcAddress(cocos, "??_7CCImage@cocos2d@@6B@")
            );
            if (imgVtable && imgVtable[1]) {
                s_imgDeletingDtorAddr = reinterpret_cast<DeletingDtorImgFn>(imgVtable[1]);
                auto res = Mod::get()->hook(
                    imgVtable[1],
                    &hookImageDeletingDtor,
                    "cocos2d::CCImage::scalar_deleting_destructor",
                    tulip::hook::TulipConvention::Default
                );
                if (!res) {
                    log::error("[ExtraHigh] Failed to hook CCImage deleting destructor: {}", res.unwrapErr());
                }
            } else {
                log::error("[ExtraHigh] Failed to resolve ??_7CCImage@cocos2d@@6B@[1]");
            }
        }
    }
}

// Track -xuhd provenance on CCImage across synchronous, async-worker, and live-reload paths.
class $modify(ExtraHighImage, CCImage) {
    static void onModify(auto& self) {
        // Priority::Early (-1000) ensures we wrap image-decoder replacement mods (e.g. prevter.imageplus
        // at priority 0) so sync/async CCImage provenance is always captured even when they bypass vanilla.
        (void)self.setHookPriority("cocos2d::CCImage::initWithImageFile", Priority::Early);
        (void)self.setHookPriority("cocos2d::CCImage::initWithImageFileThreadSafe", Priority::Early);
    }

    void destructor() {
        ExtraHighManager::get().removeImage(this);
        CCImage::~CCImage();
    }

    bool initWithImageData(
        void* pData,
        int nDataLen,
        CCImage::EImageFormat eFmt,
        int nWidth,
        int nHeight,
        int nBitsPerComponent,
        int whoknows
    ) {
        if (s_inImageFileInitDepth == 0) {
            ExtraHighManager::get().removeImage(this);
        }
        return CCImage::initWithImageData(pData, nDataLen, eFmt, nWidth, nHeight, nBitsPerComponent, whoknows);
    }

    // Loads a -xuhd PNG with the fast decoder, which gives the same pixels as the regular loader.
    // Returns false (leaving the image untouched) if the regular loader has to handle the file.
    bool initWithFastDecoder(std::string const& path) {
        if (!ExtraHighManager::isXuhdPath(path) || detectCocosImageFormat(path) != CCImage::kFmtPng) {
            return false;
        }
        auto decoded = TexturePredecoder::get().take(path);
        if (!decoded) return false;

        delete[] m_pData;
        m_pData = decoded.pixels.release();
        m_nWidth = static_cast<unsigned short>(decoded.width);
        m_nHeight = static_cast<unsigned short>(decoded.height);
        m_nBitsPerComponent = 8;
        m_bHasAlpha = true;
        m_bPreMulti = true;
        return true;
    }

    bool initWithImageFile(char const* strPath, CCImage::EImageFormat imageType) {
        auto& mgr = ExtraHighManager::get();
        mgr.removeImage(this);

        std::string resolvedPath;
        if (strPath && strPath[0] != '\0') {
            if (mgr.isMainThread()) {
                if (auto* fu = CCFileUtils::sharedFileUtils()) {
                    bool exactOnly = (s_exactFileImageDepth > 0);
                    resolvedPath = fu->fullPathForFilename(strPath, exactOnly);
                }
            }
            if (resolvedPath.empty()) {
                resolvedPath = strPath;
            }
        }

        ScopedIntIncrement depthGuard(s_inImageFileInitDepth);
        bool const isXuhd = mgr.isExtraHighActiveForScaling() && ExtraHighManager::isXuhdPath(resolvedPath);
        bool ok = (isXuhd && this->initWithFastDecoder(resolvedPath)) ||
                  CCImage::initWithImageFile(strPath, imageType);
        if (ok && isXuhd) {
            mgr.setImageScaleMultiplier(this, ExtraHighManager::kExtraHighMultiplier);
        } else {
            mgr.removeImage(this);
        }
        return ok;
    }

    bool initWithImageFileThreadSafe(char const* fullpath, CCImage::EImageFormat imageType) {
        auto& mgr = ExtraHighManager::get();
        mgr.removeImage(this);

        // Consume immutable queue-time provenance recorded on the main thread by addImageAsync
        // (so mode toggles mid-flight cannot mis-tag an already-queued async decode).
        std::optional<float> queuedMult;
        if (fullpath && fullpath[0] != '\0') {
            queuedMult = mgr.consumeAsyncProvenance(fullpath);
        }

        ScopedIntIncrement depthGuard(s_inImageFileInitDepth);
        bool ok = (queuedMult.value_or(1.0f) != 1.0f && this->initWithFastDecoder(fullpath)) ||
                  CCImage::initWithImageFileThreadSafe(fullpath, imageType);
        if (ok && fullpath && fullpath[0] != '\0') {
            float mult = queuedMult.has_value()
                ? *queuedMult
                : ((mgr.isExtraHighActiveForScaling() && ExtraHighManager::isXuhdPath(fullpath))
                    ? ExtraHighManager::kExtraHighMultiplier
                    : 1.0f);
            if (mult != 1.0f) {
                mgr.setImageScaleMultiplier(this, mult);
            } else {
                mgr.removeImage(this);
            }
        } else {
            mgr.removeImage(this);
        }
        return ok;
    }
};

class $modify(ExtraHighTexture2D, CCTexture2D) {
    static void onModify(auto& self) {
        // Priority::Early (-1000) ensures we wrap image-decoder mods (e.g. prevter.imageplus) that
        // override CCTexture2D::initWithImage and upload directly through initWithData.
        (void)self.setHookPriority("cocos2d::CCTexture2D::initWithImage", Priority::Early);
    }

    void destructor() {
        ExtraHighManager::get().removeTexture(this);
        CCTexture2D::~CCTexture2D();
    }

    bool initWithData(
        void const* data,
        CCTexture2DPixelFormat pixelFormat,
        unsigned int pixelsWide,
        unsigned int pixelsHigh,
        CCSize const& contentSize
    ) {
        if (s_inTexInitWithImageDepth == 0) {
            ExtraHighManager::get().removeTexture(this);
        }
        if (s_loadingXuhdTexture && data && pixelFormat == kCCTexture2DPixelFormat_RGBA8888 &&
            ExtraHighManager::get().isMainThread() && xuhd_mipmaps::isWanted(pixelsWide, pixelsHigh)) {
            if (!CCTexture2D::initWithData(nullptr, pixelFormat, pixelsWide, pixelsHigh, contentSize)) {
                return false;
            }
            xuhd_mipmaps::upload(this, data);
            return true;
        }
        return CCTexture2D::initWithData(data, pixelFormat, pixelsWide, pixelsHigh, contentSize);
    }

    bool initWithImage(CCImage* uiImage) {
        auto& mgr = ExtraHighManager::get();
        float const mult = mgr.getImageScaleMultiplier(uiImage);
        ScopedIntIncrement depthGuard(s_inTexInitWithImageDepth);
        bool const wasLoadingXuhdTexture = std::exchange(s_loadingXuhdTexture, mult > 1.0f);
        bool ok = CCTexture2D::initWithImage(uiImage);
        s_loadingXuhdTexture = wasLoadingXuhdTexture;
        if (ok && uiImage) {
            mgr.setTextureScaleMultiplier(this, mult);
            if (mult != 1.0f) {
                if (mult > 1.0f && !m_bHasMipmaps) xuhd_mipmaps::addTo(this);
                if (mgr.isLoggingEnabled()) {
                    log::info(
                        "[ExtraHigh] Tagged CCTexture2D {} ({}x{} px) with {}x multiplier (mipmaps={})",
                        static_cast<void*>(this),
                        this->getPixelsWide(),
                        this->getPixelsHigh(),
                        mult,
                        this->m_bHasMipmaps
                    );
                }
            }
        } else {
            mgr.removeTexture(this);
        }
        return ok;
    }

    void setAntiAliasTexParameters() {
        CCTexture2D::setAntiAliasTexParameters();
        auto& mgr = ExtraHighManager::get();
        if (this->m_bHasMipmaps && mgr.areMipmapsEnabled() &&
            mgr.getTextureScaleMultiplier(this) > 1.0f && this->getName() != 0) {
            GLint prevTex = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            glBindTexture(GL_TEXTURE_2D, this->getName());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        }
    }

    void setTexParameters(ccTexParams* texParams) {
        auto& mgr = ExtraHighManager::get();
        if (texParams && texParams->minFilter == GL_LINEAR &&
            this->m_bHasMipmaps && mgr.areMipmapsEnabled() &&
            mgr.getTextureScaleMultiplier(this) > 1.0f) {
            ccTexParams upgraded = *texParams;
            upgraded.minFilter = GL_LINEAR_MIPMAP_LINEAR;
            CCTexture2D::setTexParameters(&upgraded);
            return;
        }
        CCTexture2D::setTexParameters(texParams);
    }

    CCSize getContentSize() {
        CCSize size = CCTexture2D::getContentSize();
        float mult = ExtraHighManager::get().getTextureScaleMultiplier(this);
        if (mult != 1.0f) {
            size.width /= mult;
            size.height /= mult;
        }
        return size;
    }

    void drawAtPoint(CCPoint const& point) {
        float mult = ExtraHighManager::get().getTextureScaleMultiplier(this);
        if (mult != 1.0f) {
            float width = (static_cast<float>(this->m_uPixelsWide) * this->m_fMaxS) / mult;
            float height = (static_cast<float>(this->m_uPixelsHigh) * this->m_fMaxT) / mult;
            this->drawInRect(CCRect(point.x, point.y, width, height));
            return;
        }
        CCTexture2D::drawAtPoint(point);
    }
};

class $modify(ExtraHighTextureCache, CCTextureCache) {
    CCTexture2D* addImage(char const* fileimage, bool skipSuffix) {
        auto& mgr = ExtraHighManager::get();
        if (!fileimage || fileimage[0] == '\0') {
            return CCTextureCache::addImage(fileimage, skipSuffix);
        }

        auto* fu = CCFileUtils::sharedFileUtils();
        std::string fullpath = fu ? fu->fullPathForFilename(fileimage, skipSuffix) : std::string(fileimage);
        bool const isXuhd = mgr.isExtraHighActiveForScaling() && ExtraHighManager::isXuhdPath(fullpath);

        if (isXuhd && !mgr.isTextureUsableForXuhd(fullpath)) {
            if (fu && !skipSuffix) fu->removeFullPath(fileimage);
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            std::string fallback = ExtraHighManager::stripXuhdToUhd(fileimage);
            if (skipSuffix) {
                ScopedIntIncrement exactGuard(s_exactFileImageDepth);
                return CCTextureCache::addImage(fallback.c_str(), true);
            }
            return CCTextureCache::addImage(fallback.c_str(), false);
        }

        // Cocos only recognizes the exact path, so reuse textures cached with other slashes here.
        std::string const cachedKey = findCachedTextureKey(this, fullpath);
        if (!cachedKey.empty() && cachedKey != fullpath) {
            return static_cast<CCTexture2D*>(m_pTextures->objectForKey(cachedKey));
        }

        // Preserve any explicit custom multiplier set via extra_high::setTextureScaleMultiplier
        // on already-cached texture hits!
        bool const alreadyCached = !cachedKey.empty();
        CCTexture2D* tex = nullptr;
        if (skipSuffix) {
            ScopedIntIncrement exactGuard(s_exactFileImageDepth);
            tex = CCTextureCache::addImage(fileimage, true);
        } else {
            tex = CCTextureCache::addImage(fileimage, false);
        }

        // Decode/upload failure fallback (e.g. corrupt/truncated PNG with valid 24-byte IHDR):
        // mark the candidate unreadable, evict cached path, and retry compatible fallback!
        // If only the upload failed, Cocos returns the empty texture without caching it, so nobody else
        // would ever release it.
        if (tex && isXuhd && !alreadyCached && tex->getName() == 0 &&
            findCachedTextureKey(this, fullpath).empty()) {
            tex->release();
            tex = nullptr;
        }
        if (!tex && isXuhd) {
            log::warn(
                "[ExtraHigh] Failed to decode/upload -xuhd texture '{}'; falling back to High (-uhd)",
                fullpath
            );
            mgr.markTextureUnreadable(fullpath);
            if (fu && !skipSuffix) fu->removeFullPath(fileimage);
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            std::string fallback = ExtraHighManager::stripXuhdToUhd(fileimage);
            if (skipSuffix) {
                ScopedIntIncrement exactGuard(s_exactFileImageDepth);
                return CCTextureCache::addImage(fallback.c_str(), true);
            }
            return CCTextureCache::addImage(fallback.c_str(), false);
        }

        if (tex && isXuhd && !alreadyCached && mgr.getTextureScaleMultiplier(tex) == 1.0f) {
            mgr.setTextureScaleMultiplier(tex, ExtraHighManager::kExtraHighMultiplier);
            xuhd_mipmaps::addTo(tex);
        }
        return tex;
    }

    void addImageAsync(
        char const* path,
        CCObject* target,
        SEL_MenuHandler selector,
        int unk,
        CCTexture2DPixelFormat format
    ) {
        auto& mgr = ExtraHighManager::get();
        if (!path || path[0] == '\0') {
            CCTextureCache::addImageAsync(path, target, selector, unk, format);
            return;
        }

        auto* fu = CCFileUtils::sharedFileUtils();
        std::string fullpath = fu ? fu->fullPathForFilename(path, false) : std::string(path);

        if (mgr.isExtraHighActiveForScaling() &&
            ExtraHighManager::isXuhdPath(fullpath) &&
            !mgr.isTextureUsableForXuhd(fullpath)) {
            if (fu) fu->removeFullPath(path);
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            std::string fallback = ExtraHighManager::stripXuhdToUhd(path);
            fullpath = fu ? fu->fullPathForFilename(fallback.c_str(), false) : fallback;
        }

        // Record immutable queue-time density provenance ONLY when not already cached (so the
        // worker thread will actually run initWithImageFileThreadSafe and consume it).
        if (std::string cachedKey = findCachedTextureKey(this, fullpath); !cachedKey.empty()) {
            fullpath = std::move(cachedKey); // Cocos would load it again if the slashes differ.
        } else if (!fullpath.empty()) {
            float mult = (mgr.isExtraHighActiveForScaling() && ExtraHighManager::isXuhdPath(fullpath))
                ? ExtraHighManager::kExtraHighMultiplier
                : 1.0f;
            mgr.recordAsyncProvenance(fullpath, mult);
        }

        CCTextureCache::addImageAsync(fullpath.c_str(), target, selector, unk, format);
    }

    CCTexture2D* textureForKey(char const* key) {
        auto* tex = CCTextureCache::textureForKey(key);
        if (tex || !key || key[0] == '\0') return tex;

        auto* fu = CCFileUtils::sharedFileUtils();
        return findCachedTexture(this, fu ? fu->fullPathForFilename(key, false) : std::string(key));
    }

    void removeTextureForKey(char const* textureKeyName) {
        if (!textureKeyName || textureKeyName[0] == '\0' || !m_pTextures ||
            !ExtraHighManager::get().isMainThread()) {
            CCTextureCache::removeTextureForKey(textureKeyName);
            return;
        }

        auto* fu = CCFileUtils::sharedFileUtils();
        std::string const fullpath = fu
            ? fu->fullPathForFilename(textureKeyName, false)
            : std::string(textureKeyName);

        if (auto* tex = findCachedTexture(this, fullpath)) {
            // GD only takes unused icons and death effects out of this cache. Their sprite frames stay
            // around, so the memory is not freed, and the next load would create the texture again.
            bool const isStillUsed = tex->retainCount() > 1;
            int const deathEffect = parseDeathEffectNumber(textureKeyName, "PlayerExplosion_", ".png");

            // Icon frames cannot be removed, since GD also uses them for icons it has already unloaded
            // (PlayerObject::toggleRobotMode and toggleSpiderMode). So keep the texture for the next load.
            if (s_unloadingIconDepth > 0 && isStillUsed) return;

            if (deathEffect > 0) {
                // Globed preloads death effects and expects them to stay.
                if (Loader::get()->isModLoaded("dankmeme.globed2")) {
                    if (isStillUsed) return;
                } else {
                    releaseDeathEffectFrames(deathEffect);
                }
            }
        }

        CCTextureCache::removeTextureForKey(textureKeyName);
        // Cocos only removed the exact path. If that is still there, another mod wants to keep it.
        for (auto key = findCachedTextureKey(this, fullpath); !key.empty() && key != fullpath;
             key = findCachedTextureKey(this, fullpath)) {
            m_pTextures->removeObjectForKey(key);
        }
    }

    // GD drops the cache when it reloads textures, but the first one never dies: to start the loading
    // thread, CCTextureCache::prepareAsyncLoading loads a file that does not exist. Cocos never finishes
    // that, so the scheduler keeps the cache for its callback, and with it every texture GD had loaded
    // while starting (over 5 GB with Extra High). All later asynchronous loads end up in that first cache
    // as well, where nobody would find or free them. So empty it and keep using it instead.
    // When GD exits, the scheduler lets go of it first, and Cocos deletes it as usual.
    static void purgeSharedTextureCache() {
        auto* const cache = CCTextureCache::sharedTextureCache();
        if (cache && cache->retainCount() > 1) {
            cache->removeAllTextures();
            return;
        }
        CCTextureCache::purgeSharedTextureCache();
    }

    bool reloadTexture(char const* fileName) {
        if (!fileName || fileName[0] == '\0') {
            return CCTextureCache::reloadTexture(fileName);
        }

        auto& mgr = ExtraHighManager::get();
        auto* fu = CCFileUtils::sharedFileUtils();

        // 1. Capture previous resolved path & existing CCTexture2D* BEFORE invalidating caches!
        std::string oldKey;
        CCTexture2D* existingTex = nullptr;
        if (fu) {
            auto cacheIt = fu->m_fullPathCache.find(fileName);
            if (cacheIt != fu->m_fullPathCache.end()) {
                oldKey = cacheIt->second;
            } else {
                oldKey = fu->fullPathForFilename(fileName, false);
            }
        } else {
            oldKey = fileName;
        }

        if (!oldKey.empty()) {
            existingTex = this->textureForKey(oldKey.c_str());
        }
        if (!existingTex) {
            existingTex = this->textureForKey(fileName);
            if (existingTex) oldKey = fileName;
        }

        // 2. Invalidate ALL logical & physical candidate paths (-xuhd, -uhd, -hd, plain) across
        //    search paths in both m_fullPathCache and m_gpuFitCache (clearing stale Oversized/
        //    Unreadable entries if the user fixed/replaced the file on disk).
        std::string xuhdCand = ExtraHighManager::makeXuhdFilename(fileName);
        std::string uhdCand = ExtraHighManager::makeUhdFilename(fileName);
        std::string hdCand = ExtraHighManager::makeHdFilename(fileName);
        std::string plainCand = ExtraHighManager::stripQualitySuffix(fileName);

        mgr.invalidateGpuFitCache(oldKey);
        mgr.invalidateGpuFitCache(fileName);
        if (fu) {
            fu->removeFullPath(fileName);
            if (!xuhdCand.empty()) fu->removeFullPath(xuhdCand.c_str());
            if (!uhdCand.empty()) fu->removeFullPath(uhdCand.c_str());
            if (!hdCand.empty()) fu->removeFullPath(hdCand.c_str());
            if (!plainCand.empty()) fu->removeFullPath(plainCand.c_str());

            auto ordered = mgr.buildOrderedSearchPaths(fu);
            for (auto const& sp : ordered) {
                for (auto const& cand : {xuhdCand, uhdCand, hdCand, plainCand}) {
                    if (cand.empty()) continue;
                    std::string p = extra_high_internal::findFileInSearchPath(fu, cand, sp.path);
                    if (!p.empty()) {
                        mgr.invalidateGpuFitCache(p);
                        // Also locate existing texture under any alternate quality key if not found yet
                        if (!existingTex) {
                            if (auto* t = this->textureForKey(p.c_str())) {
                                existingTex = t;
                                oldKey = p;
                            }
                        }
                    }
                }
            }
        }

        // 3. Re-resolve the new winning physical path cleanly
        std::string newFullPath = fu ? fu->fullPathForFilename(fileName, false) : std::string(fileName);
        if (newFullPath.empty()) {
            return false;
        }

        // If texture was not previously cached, load fresh via addImage (full GPU/decode guards)
        if (!existingTex) {
            return this->addImage(fileName, false) != nullptr;
        }

        // 4. Reload existing CCTexture2D* IN PLACE using a properly owned Ref<CCImage>
        //    (fixes native Cocos's CCImage leak at 0xACF62 and preserves existing sprite pointers
        //    even when the physical path switches between -uhd.png <-> -xuhd.png!).
        auto reloadInPlaceFromPath = [&](std::string const& targetPath) -> bool {
            if (targetPath.empty()) return false;
            bool targetIsXuhd = mgr.isExtraHighActiveForScaling() && ExtraHighManager::isXuhdPath(targetPath);
            if (targetIsXuhd && !mgr.isTextureUsableForXuhd(targetPath)) {
                return false;
            }
            auto image = Ref<CCImage>::adopt(new CCImage());
            if (!image) return false;

            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            ScopedIntIncrement exactGuard(s_exactFileImageDepth);
            if (!image->initWithImageFile(targetPath.c_str(), detectCocosImageFormat(targetPath))) {
                return false;
            }
            if (!existingTex->initWithImage(image)) {
                return false;
            }
            return true;
        };

        std::string finalPath = newFullPath;
        bool ok = reloadInPlaceFromPath(finalPath);
        if (!ok && ExtraHighManager::isXuhdPath(finalPath)) {
            log::warn(
                "[ExtraHigh] Live reload failed for -xuhd texture '{}'; falling back to High (-uhd)",
                finalPath
            );
            mgr.markTextureUnreadable(finalPath);
            if (fu) fu->removeFullPath(fileName);
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            std::string fbReq = ExtraHighManager::stripXuhdToUhd(fileName);
            finalPath = fu ? fu->fullPathForFilename(fbReq.c_str(), false) : fbReq;
            ok = reloadInPlaceFromPath(finalPath);
        }

        if (ok) {
            // Re-key m_pTextures if the winning physical path changed (e.g. -uhd <-> -xuhd)
            if (m_pTextures && finalPath != oldKey) {
                Ref<CCTexture2D> keepAlive(existingTex);
                if (!oldKey.empty() && m_pTextures->objectForKey(oldKey) == existingTex) {
                    m_pTextures->removeObjectForKey(oldKey);
                }
                m_pTextures->setObject(existingTex, finalPath);
            }
            if (mgr.isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Live-reloaded texture '{}' (was '{}') -> {}x",
                    finalPath,
                    oldKey,
                    mgr.getTextureScaleMultiplier(existingTex)
                );
            }
        }
        return ok;
    }
};

class $modify(ExtraHighSprite, CCSprite) {
    void setTextureCoords(CCRect const& rect) {
        CCTexture2D* tex = m_pobBatchNode
            ? (m_pobTextureAtlas ? m_pobTextureAtlas->getTexture() : m_pobTexture)
            : m_pobTexture;

        float mult = ExtraHighManager::get().getTextureScaleMultiplier(tex);
        if (mult != 1.0f) {
            CCRect scaled(
                rect.origin.x * mult,
                rect.origin.y * mult,
                rect.size.width * mult,
                rect.size.height * mult
            );
            CCSprite::setTextureCoords(scaled);
            return;
        }
        CCSprite::setTextureCoords(rect);
    }

    void setTexture(CCTexture2D* texture) {
        auto& mgr = ExtraHighManager::get();
        float prevMult = mgr.getTextureScaleMultiplier(m_pobTexture);
        CCSprite::setTexture(texture);
        float newMult = mgr.getTextureScaleMultiplier(m_pobTexture);

        if (!m_pobBatchNode && prevMult != newMult &&
            (m_obRect.size.width > 0.0f || m_obRect.size.height > 0.0f)) {
            this->setTextureCoords(m_obRect);
        }
    }
};

// IMPORTANT (Geode 6.1.0 Modify.hpp): m_hooks is keyed by "ClassName::FunctionName" without
// signature, so each overloaded CCSpriteFrameCache::addSpriteFramesWithFile lives in its own
// distinct $modify class!

// 1-arg overload: CCSpriteFrameCache::addSpriteFramesWithFile(char const* pszPlist)
class $modify(ExtraHighSpriteFrameCache1Arg, CCSpriteFrameCache) {
    static void onModify(auto& self) {
        // Priority::Early (-1000) runs BEFORE geode.texture-loader regardless of whether
        // Texture Loader runs at priority 0 (due to missing cocos2d:: prefix) or 3000 (Priority::Last).
        if (!self.setHookPriority("cocos2d::CCSpriteFrameCache::addSpriteFramesWithFile", Priority::Early)) {
            log::warn("[ExtraHigh] Failed to set hook priority for CCSpriteFrameCache::addSpriteFramesWithFile");
        }
    }

    void addSpriteFramesWithFile(char const* pszPlist) {
        auto& mgr = ExtraHighManager::get();
        if (!pszPlist || pszPlist[0] == '\0' || !mgr.isExtraHighActiveForScaling()) {
            CCSpriteFrameCache::addSpriteFramesWithFile(pszPlist);
            return;
        }

        auto* fu = CCFileUtils::sharedFileUtils();
        if (!fu) {
            CCSpriteFrameCache::addSpriteFramesWithFile(pszPlist);
            return;
        }

        std::string_view plistView(pszPlist);
        bool const textureLoaderActive = Loader::get()->isModLoaded("geode.texture-loader");
        bool const textureLoaderSkips = plistView.starts_with("icons/") || fu->isAbsolutePath(pszPlist);

        // Vanilla path (or Texture Loader passthrough for icons/ & absolute paths):
        if (!textureLoaderActive || textureLoaderSkips) {
            std::string resolved;
            bool isXuhdPlist = resolvePlistIsXuhd(pszPlist, resolved);
            if (isXuhdPlist) {
                // Validate and bind the exact paired -xuhd texture atomically so descriptor
                // validation and texture selection can never disagree!
                auto ordered = mgr.buildOrderedSearchPaths(fu);
                bool limitUnknown = false;
                std::string pairedTex = extra_high_internal::resolvePairedXuhdTextureForPlist(
                    fu, resolved, ordered, limitUnknown
                );
                if (!pairedTex.empty()) {
                    std::string plistKey(plistView);
                    if (m_pLoadedFileNames && m_pLoadedFileNames->find(plistKey) != m_pLoadedFileNames->end()) {
                        return;
                    }
                    auto* texCache = CCTextureCache::sharedTextureCache();
                    Ref<CCDictionary> dict;
                    CCTexture2D* tex = nullptr;
                    {
                        ExtraHighManager::ScopedBypassXuhdResolution bypass;
                        dict = Ref<CCDictionary>::adopt(
                            CCDictionary::createWithContentsOfFileThreadSafe(resolved.c_str())
                        );
                        if (dict && texCache) {
                            tex = texCache->addImage(pairedTex.c_str(), false);
                        }
                    }
                    if (dict && tex && mgr.getTextureScaleMultiplier(tex) > 1.0f) {
                        std::unordered_set<std::string> preExistingKeys;
                        if (auto* framesDict = typeinfo_cast<CCDictionary*>(dict->objectForKey("frames"))) {
                            for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
                                (void)val;
                                if (key && m_pSpriteFrames && m_pSpriteFrames->objectForKey(key)) {
                                    preExistingKeys.emplace(key);
                                }
                            }
                        }
                        {
                            ScopedXuhdPlistFlag flag(true);
                            callAddSpriteFramesWithDictionary(this, dict, tex);
                        }
                        registerFormat3AliasesForNewFrames(this, dict, preExistingKeys);
                        if (m_pLoadedFileNames && !limitUnknown) {
                            m_pLoadedFileNames->insert(plistKey);
                        }
                        return;
                    }
                    // Decode/upload failed: mark unreadable and fall back to vanilla -uhd
                    mgr.markTextureUnreadable(pairedTex);
                    evictCachedPlistEntry(pszPlist);
                    ExtraHighManager::ScopedBypassXuhdResolution bypass;
                    ScopedXuhdPlistFlag flag(false);
                    std::string fallbackPlist = ExtraHighManager::stripXuhdToUhd(pszPlist);
                    CCSpriteFrameCache::addSpriteFramesWithFile(fallbackPlist.c_str());
                    return;
                }
            }
            ScopedXuhdPlistFlag flag(false);
            CCSpriteFrameCache::addSpriteFramesWithFile(pszPlist);
            return;
        }

        // Texture Loader is active: check m_pLoadedFileNames FIRST before probing search paths!
        std::string plistKey(plistView);
        if (m_pLoadedFileNames && m_pLoadedFileNames->find(plistKey) != m_pLoadedFileNames->end()) {
            return;
        }

        // Prevent re-entry while stacking without prematurely inserting into m_pLoadedFileNames
        ScopedStackedPlistGuard stackGuard(plistKey);
        if (!stackGuard.active) {
            return;
        }

        auto orderedSearchPaths = mgr.buildOrderedSearchPaths(fu);
        if (!extra_high_internal::hasAnyUsableXuhdPlist(fu, plistKey, orderedSearchPaths)) {
            // No -xuhd.plist exists in any search path: delegate directly to Texture Loader.
            // PNG-only 2x upscales (-uhd.plist + -xuhd.png) still work cleanly via FileUtilsHooks.
            ScopedXuhdPlistFlag flag(false);
            CCSpriteFrameCache::addSpriteFramesWithFile(pszPlist);
            return;
        }

        // Strict priority-ordered stacked pass matching Texture Loader's partial-sheet
        // stacking + format-3 aliases + lazy texture upload + isolated exact-path loading!
        std::string xuhdCand = ExtraHighManager::makeXuhdFilename(plistView);
        std::string uhdCand = ExtraHighManager::makeUhdFilename(plistView);
        std::string hdCand = ExtraHighManager::makeHdFilename(plistView);
        std::string plainCand = ExtraHighManager::stripQualitySuffix(plistView);

        auto* texCache = CCTextureCache::sharedTextureCache();
        bool loadedAnySheet = false;
        bool anyLimitUnknown = false;

        auto loadSheetFromDict = [&](
            CCDictionary* dict,
            std::string const& exactTexPath,
            bool isXuhdSheet,
            std::string const& plistPathForLog
        ) -> bool {
            if (!dict || !texCache) return false;

            int format = getPlistFormat(dict);
            // Lazy texture upload: skip uploading GPU textures for sheets completely shadowed
            // by higher-priority packs!
            if (!sheetHasAnyUnloadedFramesOrAliases(this, dict, format)) {
                if (mgr.isLoggingEnabled()) {
                    log::info(
                        "[ExtraHigh] Skipped shadowed sheet '{}' (0 unloaded frames/aliases)",
                        plistPathForLog
                    );
                }
                return true;
            }

            // Snapshot pre-existing frame names for format-3 alias protection
            std::unordered_set<std::string> preExistingKeys;
            if (format == 3) {
                if (auto* framesDict = typeinfo_cast<CCDictionary*>(dict->objectForKey("frames"))) {
                    preExistingKeys.reserve(framesDict->count());
                    for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
                        (void)val;
                        if (key && m_pSpriteFrames && m_pSpriteFrames->objectForKey(key)) {
                            preExistingKeys.emplace(key);
                        }
                    }
                }
            }

            // Isolate exact-path texture upload inside ScopedBypassXuhdResolution so vanilla's
            // fallback GJ_GameSheet-uhd.png can NEVER be redirected back to a higher-priority pack!
            CCTexture2D* tex = nullptr;
            {
                ExtraHighManager::ScopedBypassXuhdResolution bypass;
                tex = texCache->addImage(exactTexPath.c_str(), false);
            }

            if (!tex) {
                if (ExtraHighManager::isXuhdPath(exactTexPath)) {
                    mgr.markTextureUnreadable(exactTexPath);
                }
                return false;
            }
            if (isXuhdSheet && mgr.getTextureScaleMultiplier(tex) <= 1.0f) {
                return false;
            }

            {
                ScopedXuhdPlistFlag flag(isXuhdSheet);
                callAddSpriteFramesWithDictionary(this, dict, tex);
            }
            if (format == 3) {
                registerFormat3AliasesForNewFrames(this, dict, preExistingKeys);
            }

            if (mgr.isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Stacked {} spritesheet '{}' with '{}'",
                    isXuhdSheet ? "-xuhd" : "standard",
                    plistPathForLog,
                    exactTexPath
                );
            }
            return true;
        };

        for (auto const& sp : orderedSearchPaths) {
            // 1. Check -xuhd.plist in this search path first
            if (!xuhdCand.empty()) {
                std::string foundXuhd = extra_high_internal::findFileInSearchPath(fu, xuhdCand, sp.path);
                if (!foundXuhd.empty()) {
                    bool limitUnknown = false;
                    std::string pairedTex = extra_high_internal::resolvePairedXuhdTextureForPlist(
                        fu, foundXuhd, orderedSearchPaths, limitUnknown
                    );
                    if (!pairedTex.empty()) {
                        Ref<CCDictionary> dict;
                        {
                            ExtraHighManager::ScopedBypassXuhdResolution bypass;
                            dict = Ref<CCDictionary>::adopt(
                                CCDictionary::createWithContentsOfFileThreadSafe(foundXuhd.c_str())
                            );
                        }
                        if (loadSheetFromDict(dict, pairedTex, true, foundXuhd)) {
                            loadedAnySheet = true;
                            if (limitUnknown) anyLimitUnknown = true;
                            continue;
                        }
                    } else {
                        log::warn(
                            "[ExtraHigh] Stacked spritesheet '{}' rejected (missing/oversized paired -xuhd texture); falling back within pack",
                            foundXuhd
                        );
                    }
                }
            }

            if (sp.isExtraApiPath) {
                continue;
            }

            // 2. Fall back to highest-quality non-xuhd plist within THIS search path (-uhd -> -hd -> plain)
            std::string foundStd;
            if (!uhdCand.empty()) {
                foundStd = extra_high_internal::findFileInSearchPath(fu, uhdCand, sp.path);
            }
            if (foundStd.empty() && !hdCand.empty()) {
                foundStd = extra_high_internal::findFileInSearchPath(fu, hdCand, sp.path);
            }
            if (foundStd.empty() && !plainCand.empty()) {
                foundStd = extra_high_internal::findFileInSearchPath(fu, plainCand, sp.path);
            }

            if (!foundStd.empty()) {
                Ref<CCDictionary> dict;
                {
                    ExtraHighManager::ScopedBypassXuhdResolution bypass;
                    dict = Ref<CCDictionary>::adopt(
                        CCDictionary::createWithContentsOfFileThreadSafe(foundStd.c_str())
                    );
                }
                if (dict) {
                    bool limitUnknown = false;
                    std::string exactTex = resolveExactTextureForStandardPlistInStack(
                        fu, foundStd, dict, orderedSearchPaths, limitUnknown
                    );
                    bool loaded = loadSheetFromDict(dict, exactTex, false, foundStd);
                    if (!loaded && ExtraHighManager::isXuhdPath(exactTex)) {
                        // PNG-only -xuhd overlay failed decode; retry with the sheet's own -uhd texture
                        std::string retryTex = resolveExactTextureForStandardPlistInStack(
                            fu, foundStd, dict, orderedSearchPaths, limitUnknown
                        );
                        if (!retryTex.empty() && retryTex != exactTex) {
                            loaded = loadSheetFromDict(dict, retryTex, false, foundStd);
                        }
                    }
                    if (loaded) {
                        loadedAnySheet = true;
                        if (limitUnknown) anyLimitUnknown = true;
                    }
                }
            }
        }

        // Insert into m_pLoadedFileNames ONLY after at least one sheet loaded cleanly and
        // GPU limits were known (provisional LimitUnknown loads remain re-validatable).
        if (loadedAnySheet && !anyLimitUnknown && m_pLoadedFileNames) {
            m_pLoadedFileNames->insert(plistKey);
        }
    }
};

// Loads a death effect again if its frames were released too early. GD only keeps track of one effect, but
// mods can use several (Separate Dual Icons gives player 2 its own).
class $modify(ExtraHighSpriteFrameLookup, CCSpriteFrameCache) {
    static void onModify(auto& self) {
        // Has to run inside Geode's hook, which replaces missing frames with a placeholder.
        if (!self.setHookPriority("cocos2d::CCSpriteFrameCache::spriteFrameByName", Priority::VeryLate)) {
            log::warn("[ExtraHigh] Failed to set hook priority for CCSpriteFrameCache::spriteFrameByName");
        }
    }

    CCSpriteFrame* spriteFrameByName(char const* pszName) {
        auto* frame = CCSpriteFrameCache::spriteFrameByName(pszName);
        if (frame || !pszName || !ExtraHighManager::get().isMainThread() || s_releasedDeathEffects.empty()) {
            return frame;
        }

        int const number = parseDeathEffectNumber(pszName, "playerExplosion_", "_");
        if (s_releasedDeathEffects.erase(number) == 0) return nullptr;

        std::string const name = fmt::format("PlayerExplosion_{:02}", number);
        CCTextureCache::sharedTextureCache()->addImage((name + ".png").c_str(), false);
        this->addSpriteFramesWithFile((name + ".plist").c_str());
        return CCSpriteFrameCache::spriteFrameByName(pszName);
    }
};

// Lets ExtraHighTextureCache::removeTextureForKey recognize icons. Runs after the hooks of icon mods, because
// they have to be able to remove their own textures.
class $modify(ExtraHighIconUnloadGameManager, GameManager) {
    static void onModify(auto& self) {
        if (!self.setHookPriority("GameManager::unloadIcon", Priority::VeryLate)) {
            log::warn("[ExtraHigh] Failed to set hook priority for GameManager::unloadIcon");
        }
    }

    void unloadIcon(int id, int type, int requestID) {
        ScopedIntIncrement unloadingGuard(s_unloadingIconDepth);
        GameManager::unloadIcon(id, type, requestID);
    }
};

// 2-arg overload: CCSpriteFrameCache::addSpriteFramesWithFile(char const* plist, char const* textureFileName)
class $modify(ExtraHighSpriteFrameCache2ArgFile, CCSpriteFrameCache) {
    void addSpriteFramesWithFile(char const* plist, char const* textureFileName) {
        std::string resolvedPlist;
        bool isXuhdPlist = resolvePlistIsXuhd(plist, resolvedPlist);

        if (isXuhdPlist && textureFileName && textureFileName[0] != '\0') {
            auto* fu = CCFileUtils::sharedFileUtils();
            std::string resolvedTex = fu
                ? fu->fullPathForFilename(textureFileName, false)
                : std::string(textureFileName);
            bool texIsUsableXuhd = ExtraHighManager::isXuhdPath(resolvedTex) &&
                                   ExtraHighManager::get().isTextureUsableForXuhd(resolvedTex);
            if (!texIsUsableXuhd) {
                log::warn(
                    "[ExtraHigh] -xuhd plist '{}' paired with non-ExtraHigh texture '{}'; falling back to -uhd plist",
                    resolvedPlist, resolvedTex
                );
                evictCachedPlistEntry(plist);
                ExtraHighManager::ScopedBypassXuhdResolution bypass;
                ScopedXuhdPlistFlag flag(false);
                std::string fallbackPlist = ExtraHighManager::stripXuhdToUhd(plist);
                CCSpriteFrameCache::addSpriteFramesWithFile(fallbackPlist.c_str(), textureFileName);
                return;
            }
        }

        ScopedXuhdPlistFlag flag(isXuhdPlist);
        CCSpriteFrameCache::addSpriteFramesWithFile(plist, textureFileName);
    }
};

// 2-arg overload: CCSpriteFrameCache::addSpriteFramesWithFile(char const* pszPlist, CCTexture2D* pobTexture)
class $modify(ExtraHighSpriteFrameCache2ArgTex, CCSpriteFrameCache) {
    void addSpriteFramesWithFile(char const* pszPlist, CCTexture2D* pobTexture) {
        std::string resolvedPlist;
        bool isXuhdPlist = resolvePlistIsXuhd(pszPlist, resolvedPlist);

        if (isXuhdPlist && pobTexture &&
            ExtraHighManager::get().getTextureScaleMultiplier(pobTexture) <= 1.0f) {
            log::warn(
                "[ExtraHigh] -xuhd plist '{}' paired with 1x CCTexture2D; falling back to -uhd plist",
                resolvedPlist
            );
            evictCachedPlistEntry(pszPlist);
            ExtraHighManager::ScopedBypassXuhdResolution bypass;
            ScopedXuhdPlistFlag flag(false);
            std::string fallbackPlist = ExtraHighManager::stripXuhdToUhd(pszPlist);
            CCSpriteFrameCache::addSpriteFramesWithFile(fallbackPlist.c_str(), pobTexture);
            return;
        }

        ScopedXuhdPlistFlag flag(isXuhdPlist);
        CCSpriteFrameCache::addSpriteFramesWithFile(pszPlist, pobTexture);
    }
};

// Separate $modify class for private CCSpriteFrameCache::addSpriteFramesWithDictionary.
// Snapshots pre-existing CCSpriteFrame* pointers before calling original so surviving frames
// are NEVER cumulatively double-halved across stacked or repeated sheet loads.
class $modify(ExtraHighSpriteFrameCacheDict, CCSpriteFrameCache) {
    void addSpriteFramesWithDictionary(CCDictionary* pobDictionary, CCTexture2D* pobTexture) {
        bool const shouldNormalize = isCurrentPlistXuhd() && pobDictionary && pobTexture && m_pSpriteFrames;
        float const mult = shouldNormalize
            ? ExtraHighManager::get().getTextureScaleMultiplier(pobTexture)
            : 1.0f;

        CCDictionary* framesDict = (shouldNormalize && mult != 1.0f)
            ? typeinfo_cast<CCDictionary*>(pobDictionary->objectForKey("frames"))
            : nullptr;

        std::unordered_set<CCSpriteFrame*> preExistingFrames;
        if (framesDict) {
            preExistingFrames.reserve(framesDict->count());
            for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
                (void)val;
                if (auto* existing = static_cast<CCSpriteFrame*>(m_pSpriteFrames->objectForKey(key))) {
                    preExistingFrames.insert(existing);
                }
            }
        }

        callAddSpriteFramesWithDictionary(this, pobDictionary, pobTexture);

        if (!framesDict) {
            return;
        }

        size_t scaledCount = 0;
        for (auto [key, val] : CCDictionaryExt<char const*, CCObject*, false>(framesDict)) {
            (void)val;
            auto* frame = static_cast<CCSpriteFrame*>(m_pSpriteFrames->objectForKey(key));
            if (frame && frame->getTexture() == pobTexture && !preExistingFrames.contains(frame)) {
                scaleSpriteFrameByInverse(frame, mult);
                preExistingFrames.insert(frame);
                ++scaledCount;
            }
        }

        if (scaledCount > 0 && ExtraHighManager::get().isLoggingEnabled()) {
            log::info(
                "[ExtraHigh] Scaled {} newly created sprite frames from -xuhd plist by 1/{}",
                scaledCount, mult
            );
        }
    }
};

// CCBMFontConfiguration::create (0x49070) inlines initWithFNTfile on Win64 and calls
// parseConfigFile directly before FNTConfigLoadFile caches the config.
class $modify(ExtraHighBMFontConfigCreate, CCBMFontConfiguration) {
    static CCBMFontConfiguration* create(char const* FNTfile) {
        std::string resolvedFnt;
        std::string validatedAtlas;
        bool limitUnknown = false;
        bool validatedXuhd = extra_high_internal::resolveValidatedXuhdFont(
            CCFileUtils::sharedFileUtils(), FNTfile, resolvedFnt, validatedAtlas, limitUnknown
        );

        ScopedIntIncrement depthGuard(s_inBMFontCreateDepth);
        auto* cfg = CCBMFontConfiguration::create(FNTfile);
        if (cfg) {
            normalizeBMFontConfiguration(cfg, FNTfile, validatedXuhd, resolvedFnt, validatedAtlas);
        }
        return cfg;
    }
};

// Direct initWithFNTfile callers (skipped when already inside create()).
class $modify(ExtraHighBMFontConfigInit, CCBMFontConfiguration) {
    bool initWithFNTfile(char const* FNTfile) {
        if (s_inBMFontCreateDepth > 0) {
            return CCBMFontConfiguration::initWithFNTfile(FNTfile);
        }

        std::string resolvedFnt;
        std::string validatedAtlas;
        bool limitUnknown = false;
        bool validatedXuhd = extra_high_internal::resolveValidatedXuhdFont(
            CCFileUtils::sharedFileUtils(), FNTfile, resolvedFnt, validatedAtlas, limitUnknown
        );

        if (!CCBMFontConfiguration::initWithFNTfile(FNTfile)) {
            return false;
        }

        normalizeBMFontConfiguration(this, FNTfile, validatedXuhd, resolvedFnt, validatedAtlas);
        return true;
    }
};

// GD's independent .fnt parser used by MultilineBitmapFont / TextArea.
// Uses the exact same resolveValidatedXuhdFont predicate as CCBMFontConfiguration so
// CCLabelBMFont and TextArea/MultilineBitmapFont can NEVER diverge!
class $modify(ExtraHighFontObject, FontObject) {
    void parseConfigFile(char const* font, float scale) {
        std::string resolvedFnt;
        std::string validatedAtlas;
        bool limitUnknown = false;
        bool validatedXuhd = extra_high_internal::resolveValidatedXuhdFont(
            CCFileUtils::sharedFileUtils(), font, resolvedFnt, validatedAtlas, limitUnknown
        );

        FontObject::parseConfigFile(font, scale);

        if (validatedXuhd) {
            constexpr float invScale = 1.0f / ExtraHighManager::kExtraHighMultiplier;
            for (auto& [ch, width] : m_fontWidths) {
                width = static_cast<unsigned int>(std::lround(static_cast<float>(width) * invScale));
            }
            for (auto& [ch, advance] : m_fontAdvances) {
                advance = static_cast<unsigned int>(std::lround(static_cast<float>(advance) * invScale));
            }
            if (ExtraHighManager::get().isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Scaled FontObject '{}' ({} widths, {} advances) by 0.5x",
                    resolvedFnt, m_fontWidths.size(), m_fontAdvances.size()
                );
            }
        }
    }
};

class $modify(ExtraHighParticleSystemQuad, CCParticleSystemQuad) {
    void initTexCoordsWithRect(CCRect const& rect) {
        CCTexture2D* tex = this->getTexture();
        float mult = ExtraHighManager::get().getTextureScaleMultiplier(tex);
        if (mult != 1.0f) {
            CCRect const original = rect;
            CCRect scaled(
                original.origin.x * mult,
                original.origin.y * mult,
                original.size.width * mult,
                original.size.height * mult
            );
            CCParticleSystemQuad::initTexCoordsWithRect(scaled);
            this->m_tTextureRect = original;
            return;
        }
        CCParticleSystemQuad::initTexCoordsWithRect(rect);
    }
};

// Catch any CCTexture2D inserted directly into CCTextureCache::m_pTextures under a -xuhd key
// (e.g. Async Load API / Globed icon preloader or other custom OpenGL texture loaders that
// bypass CCTexture2D::initWithImage). Fast-path rejects non-xuhd keys in nanoseconds without
// touching CCTextureCache before Cocos initializes.
class $modify(ExtraHighDict, CCDictionary) {
    void setObject(CCObject* pObject, std::string const& key) {
        CCDictionary::setObject(pObject, key);

        if (!pObject || key.size() < 10) return;

        auto& mgr = ExtraHighManager::get();
        if (!mgr.isExtraHighActiveForScaling() || !mgr.isMainThread()) return;
        if (!ExtraHighManager::isXuhdPath(key)) return;

        auto* tc = CCTextureCache::sharedTextureCache();
        if (!tc || this != tc->m_pTextures) return;

        auto* tex = static_cast<CCTexture2D*>(pObject);
        if (mgr.getTextureScaleMultiplier(tex) == 1.0f) {
            mgr.setTextureScaleMultiplier(tex, ExtraHighManager::kExtraHighMultiplier);
            xuhd_mipmaps::addTo(tex);
            if (mgr.isLoggingEnabled()) {
                log::info(
                    "[ExtraHigh] Tagged cached CCTexture2D {} ({}x{} px, key '{}') with {}x multiplier (mipmaps={})",
                    static_cast<void*>(tex),
                    tex->getPixelsWide(),
                    tex->getPixelsHigh(),
                    key,
                    ExtraHighManager::kExtraHighMultiplier,
                    tex->m_bHasMipmaps
                );
            }
        }
    }
};
