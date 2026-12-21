#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class ExtraHighManager {
public:
    static constexpr float kExtraHighMultiplier = 2.0f;
    static constexpr int kVideoOptionsExtraHighQuality = 4;
    static constexpr int kVanillaHighQuality = 3;

    enum class GpuFitStatus {
        Fits,
        Oversized,
        Unreadable,
        LimitUnknown
    };

    enum class PlistTexMetaStatus {
        Found,
        Absent,
        ParseError
    };

    struct PlistTexMetaResult {
        PlistTexMetaStatus status = PlistTexMetaStatus::ParseError;
        std::string textureFileName;
        // Size and hash of the file's contents (see rememberXuhdPlistContents).
        size_t contentSize = 0;
        size_t contentHash = 0;
    };

    struct SearchCandidate {
        std::string path;
        bool isExtraApiPath = false;
    };

    class ScopedBypassXuhdResolution {
    public:
        ScopedBypassXuhdResolution();
        ~ScopedBypassXuhdResolution();
        ScopedBypassXuhdResolution(ScopedBypassXuhdResolution const&) = delete;
        ScopedBypassXuhdResolution& operator=(ScopedBypassXuhdResolution const&) = delete;

    private:
        bool m_previous;
    };

    static ExtraHighManager& get();

    // Thread identification (main thread vs async image worker threads)
    void recordMainThreadId();
    bool isMainThread() const;

    // Quality state, persistence, and crash-loop recovery guard
    void loadSavedStateOnce();
    bool isExtraHighEnabled() const;
    void setExtraHighEnabled(bool enabled);

    void updateCachedBaseScaleFactor(float scaleFactor);
    float getCachedBaseScaleFactor() const;
    bool isExtraHighActiveForScaling() const;

    void setLoadingGuard(bool active);
    bool consumeCrashGuardTripped();

    float getEffectiveScaleFactor() const;
    std::string getQualitySuffix() const;

    // Debug logging & mipmap setting caches
    bool isLoggingEnabled() const;
    void setLoggingEnabled(bool enabled);
    bool areMipmapsEnabled() const;
    void setMipmapsEnabled(bool enabled);

    // Scoped reload coordination between VideoOptionsLayer::onApply and GameManager
    void setPendingTextureReload(bool pending);
    bool consumePendingTextureReload();
    void clearPendingTextureReload();

    // Per-texture scale registry (thread-safe)
    float getTextureScaleMultiplier(cocos2d::CCTexture2D* texture) const;
    void setTextureScaleMultiplier(cocos2d::CCTexture2D* texture, float multiplier);
    void removeTexture(cocos2d::CCTexture2D* texture);

    // Per-CCImage scale registry for sync/async/reload tagging (thread-safe)
    float getImageScaleMultiplier(cocos2d::CCImage* image) const;
    void setImageScaleMultiplier(cocos2d::CCImage* image, float multiplier);
    void removeImage(cocos2d::CCImage* image);

    // Immutable queue-time async provenance (main thread -> worker thread)
    void recordAsyncProvenance(std::string const& fullPath, float multiplier);
    std::optional<float> consumeAsyncProvenance(std::string const& fullPath);

    // GPU GL_MAX_TEXTURE_SIZE safety guard & runtime decode-failure tracking
    int refreshMaxTextureSize();
    int getMaxSupportedTextureSize();
    GpuFitStatus evaluateTextureGpuFit(std::string const& fullPath);
    bool isTextureUsableForXuhd(std::string const& fullPath);
    void markTextureUnreadable(std::string const& fullPath);
    void invalidateGpuFitCache(std::string const& fullPath);
    void clearGpuFitCache();
    bool isMaxTextureSizeKnown() const;

    // Remembers which texture a -xuhd.plist / -xuhd.fnt was paired with (empty = rejected), so the
    // descriptor is not read and parsed again on every lookup. Thread-safe. Entries only apply to
    // the search paths they were resolved with, and are all dropped together with the GPU fit cache
    // (reload, quality toggle, file cache purge, texture found unreadable).
    // Take `descriptorCacheEpoch()` before validating: a result that raced with a clear is discarded.
    uint64_t descriptorCacheEpoch() const;
    std::optional<std::string> findDescriptorPairing(std::string const& key, size_t searchPathHash) const;
    void storeDescriptorPairing(
        std::string const& key, size_t searchPathHash, std::string texturePath, uint64_t epoch
    );
    static size_t hashSearchPaths(std::vector<SearchCandidate> const& paths);

    // Recognizes the contents of accepted -xuhd.plist files. Code that parses a plist from memory
    // (Async Load API) never sees its path, and hand-made packs may not name a -xuhd texture in the
    // metadata, so the contents are the only reliable way to tell that the frames need halving.
    void rememberXuhdPlistContents(PlistTexMetaResult const& meta);
    bool isKnownXuhdPlistContents(void const* data, size_t size) const;

    // Public API extra search paths
    geode::Result<> registerExtraHighSearchPath(std::filesystem::path const& path);
    geode::Result<> unregisterExtraHighSearchPath(std::filesystem::path const& path);
    std::vector<std::string> getExtraSearchPaths() const;
    std::vector<SearchCandidate> buildOrderedSearchPaths(cocos2d::CCFileUtils* fu) const;

    // Runtime cache cleanup (e.g. on TexturesUnloaded)
    void clearRuntimeCaches();

    // Thread-local bypass query for CCFileUtils hook
    static bool isXuhdResolutionBypassed();

    // Path & suffix helpers
    static bool isSupportedAssetExtension(std::string_view path);
    static bool isImageExtension(std::string_view path);
    static bool isPlistExtension(std::string_view path);
    static bool isFntExtension(std::string_view path);

    static bool isXuhdPath(std::string_view path);
    static bool hasUhdSuffix(std::string_view path);
    static bool hasHdSuffix(std::string_view path);

    static std::string stripQualitySuffix(std::string_view filename);
    static std::string makeXuhdFilename(std::string_view filename);
    static std::string makeUhdFilename(std::string_view filename);
    static std::string makeHdFilename(std::string_view filename);
    static std::string stripXuhdToUhd(std::string_view filename);
    static std::string replaceExtension(std::string_view path, std::string_view newExt);
    static std::string_view filenamePart(std::string_view path);
    static std::string directoryPart(std::string_view path);
    static std::string joinRelativeToDir(std::string_view dir, std::string_view rel);
    static bool isVanillaResourceSearchPath(std::string_view searchPath, std::string_view defaultRoot);
    static std::filesystem::path toNativePath(std::string_view path);
    static std::string normalizeSearchPath(std::filesystem::path const& path);

    static PlistTexMetaResult extractPlistTextureFileName(std::string const& plistPath);
    static std::string extractFntPageFileName(std::string const& fntPath);
    static bool probeImageDimensions(std::string const& fullPath, uint32_t& outWidth, uint32_t& outHeight);

private:
    struct AsyncProvenanceEntry {
        float multiplier = 1.0f;
        uint64_t generation = 0;
        uint32_t pendingCount = 0;
    };

    ExtraHighManager() = default;

    std::atomic<bool> m_stateLoaded{false};
    std::atomic<bool> m_enabled{false};
    std::atomic<bool> m_loggingEnabled{false};
    std::atomic<bool> m_mipmapsEnabled{true};
    std::atomic<bool> m_loadingGuardActive{false};
    std::atomic<bool> m_crashGuardTripped{false};
    std::atomic<bool> m_pendingTextureReload{false};
    std::atomic<float> m_cachedBaseScaleFactor{1.0f};
    std::atomic<int> m_maxTextureSize{0};
    std::atomic<size_t> m_taggedTextureCount{0};
    std::atomic<uint64_t> m_reloadGeneration{1};

    std::atomic<bool> m_mainThreadRecorded{false};
    std::thread::id m_mainThreadId{};

    mutable std::shared_mutex m_textureMutex;
    std::unordered_map<cocos2d::CCTexture2D*, float> m_textureScales;

    mutable std::mutex m_imageMutex;
    std::unordered_map<cocos2d::CCImage*, float> m_imageScales;

    mutable std::mutex m_asyncProvMutex;
    std::unordered_map<std::string, AsyncProvenanceEntry> m_asyncProvenance;

    struct DescriptorPairing {
        size_t searchPathHash = 0;
        std::string texturePath;
    };

    void clearDescriptorPairingsLocked();

    mutable std::mutex m_gpuCacheMutex;
    std::unordered_map<std::string, GpuFitStatus> m_textureFitsCache;
    std::unordered_set<std::string> m_decodeFailedPaths;
    std::unordered_map<std::string, DescriptorPairing> m_descriptorPairings;
    uint64_t m_descriptorCacheEpoch = 0;

    // Content size -> hashes. Never cleared: an entry stays correct for as long as the bytes match.
    mutable std::mutex m_plistContentsMutex;
    std::unordered_map<size_t, std::unordered_set<size_t>> m_xuhdPlistContents;

    mutable std::mutex m_searchPathMutex;
    std::vector<std::string> m_extraSearchPaths;
};

namespace extra_high_internal {
    // Implemented in FileUtilsHooks.cpp using CCFileUtils::getPathForFilename cleanly.
    std::string findFileInSearchPath(
        cocos2d::CCFileUtils* fu,
        std::string const& candidateName,
        std::string const& searchPath
    );

    // Checks whether `searchPath` ships its own descriptor (.plist or .fnt) for the given stem.
    bool searchPathHasOwnDescriptorForAsset(
        cocos2d::CCFileUtils* fu,
        std::string_view assetName,
        std::string const& searchPath
    );

    // Resolves a PNG-only -xuhd override from higher-priority packs (skipping packs that ship
    // their own descriptor for the sheet) for a vanilla Resources/ -uhd texture.
    std::string resolvePngOnlyOverrideForVanillaTexture(
        cocos2d::CCFileUtils* fu,
        std::string const& vanillaAbsTexturePath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    );

    // Atomically resolves and validates the paired -xuhd texture for a -xuhd.plist.
    // Returns the winning -xuhd texture path if valid & usable, or empty string to reject.
    std::string resolvePairedXuhdTextureForPlist(
        cocos2d::CCFileUtils* fu,
        std::string const& foundPlistPath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    );

    // Atomically resolves and validates the paired -xuhd texture for a -xuhd.fnt.
    std::string resolvePairedXuhdTextureForFnt(
        cocos2d::CCFileUtils* fu,
        std::string const& foundFntPath,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths,
        bool& outWasLimitUnknown
    );

    // Shared validator used identically by CCBMFontConfiguration::create, initWithFNTfile,
    // and FontObject::parseConfigFile so CCLabelBMFont and TextArea/MultilineBitmapFont never diverge.
    bool resolveValidatedXuhdFont(
        cocos2d::CCFileUtils* fu,
        char const* fntFile,
        std::string& outResolvedFnt,
        std::string& outValidatedAtlas,
        bool& outWasLimitUnknown
    );

    // Returns true if any search path contains a usable -xuhd.plist for `pszPlist`.
    bool hasAnyUsableXuhdPlist(
        cocos2d::CCFileUtils* fu,
        std::string const& pszPlist,
        std::vector<ExtraHighManager::SearchCandidate> const& orderedSearchPaths
    );

    // Installed from main.cpp on mod load to hook scalar/vector deleting destructors via vtables.
    void installDeletingDestructorHooks();

    // Installed from main.cpp on mod load (Geode BitmapFont) and ModsLoaded (AsyncLoad, More Icons).
    void installCoreInteropHooks();
    void installModInteropHooks();

    // Adds mip level 1 with trilinear filtering (+ AF) to a tagged -xuhd CCTexture2D,
    // safely handling immutable 1-level glTexStorage2D textures (e.g. AsyncLoad).
    void applyXuhdMipmapsToTexture(cocos2d::CCTexture2D* tex);
}
