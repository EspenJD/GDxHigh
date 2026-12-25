#include "ExtraHighManager.hpp"
#include "image/TexturePredecoder.hpp"

#include <Geode/Geode.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/LoadingLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/VideoOptionsLayer.hpp>

using namespace geode::prelude;

namespace {
    void ensureHighBaseQualityIfExtraHighActive() {
        auto& mgr = ExtraHighManager::get();
        if (auto* director = CCDirector::sharedDirector()) {
            mgr.updateCachedBaseScaleFactor(director->getContentScaleFactor());
        }
        if (!mgr.isExtraHighEnabled()) return;

        if (auto* gm = GameManager::sharedState()) {
            if (gm->m_texQuality != ExtraHighManager::kVanillaHighQuality) {
                gm->m_texQuality = ExtraHighManager::kVanillaHighQuality;
            }
        }

        if (auto* director = CCDirector::sharedDirector()) {
            if (director->getLoadedTextureQuality() != kTextureQualityHigh) {
                director->updateContentScale(kTextureQualityHigh);
            }
            mgr.updateCachedBaseScaleFactor(director->getContentScaleFactor());
        }
    }
}

class $modify(ExtraHighDirector, CCDirector) {
    void setContentScaleFactor(float scaleFactor) {
        CCDirector::setContentScaleFactor(scaleFactor);
        ExtraHighManager::get().updateCachedBaseScaleFactor(this->getContentScaleFactor());
    }
};

class $modify(ExtraHighVideoOptionsLayer, VideoOptionsLayer) {
    struct Fields {
        bool m_bypassPackPrompt = false;
    };

    bool init() {
        // Clear any stale reload flag when opening Video Options.
        ExtraHighManager::get().clearPendingTextureReload();

        if (!VideoOptionsLayer::init()) {
            return false;
        }

        if (ExtraHighManager::get().isExtraHighEnabled()) {
            this->updateTextureQuality(ExtraHighManager::kVideoOptionsExtraHighQuality);
        }
        return true;
    }

    void updateTextureQuality(int quality) {
        if (quality > ExtraHighManager::kVideoOptionsExtraHighQuality) {
            quality = 0;
        } else if (quality < 0) {
            quality = ExtraHighManager::kVideoOptionsExtraHighQuality;
        }

        if (quality == ExtraHighManager::kVideoOptionsExtraHighQuality) {
            m_textureQuality = ExtraHighManager::kVideoOptionsExtraHighQuality;
            if (m_qualityLabel) {
                m_qualityLabel->setString("Extra High");
                // Matches vanilla VideoOptionsLayer::updateTextureQuality constants (100.0f, 0.75f, 0.0f)
                m_qualityLabel->limitLabelWidth(100.0f, 0.75f, 0.0f);
            }
            return;
        }

        VideoOptionsLayer::updateTextureQuality(quality);
    }

    void onApply(CCObject* sender) {
        auto& mgr = ExtraHighManager::get();
        auto* gm = GameManager::sharedState();

        bool const wasExtraHigh = mgr.isExtraHighEnabled();
        bool const wantsExtraHigh = (m_textureQuality == ExtraHighManager::kVideoOptionsExtraHighQuality);
        int const mappedQuality = wantsExtraHigh
            ? ExtraHighManager::kVanillaHighQuality
            : m_textureQuality;
        bool const extraHighChanged = (wasExtraHigh != wantsExtraHigh);

        // When enabling Extra High without any active -xuhd pack, let the user choose between
        // automatic download from GitHub Releases, manual GitHub download, or skipping.
        if (!m_fields->m_bypassPackPrompt &&
            extraHighChanged &&
            wantsExtraHigh &&
            !mgr.hasAnyActiveXuhdPack()) {
            Ref<ExtraHighVideoOptionsLayer> selfRef(this);
            Ref<CCObject> senderRef(sender);
            extra_high_internal::showPackDownloadPopup(
                true,
                [selfRef, senderRef]() {
                    if (!selfRef || !selfRef->getParent()) return;
                    selfRef->m_fields->m_bypassPackPrompt = true;
                    selfRef->onApply(senderRef.data());
                    selfRef->m_fields->m_bypassPackPrompt = false;
                }
            );
            return;
        }

        // Always keep GD's persisted m_texQuality within vanilla bounds (0..3), using 3 (High)
        // when Extra High is selected so uninstalling the mod cleanly falls back to High.
        m_textureQuality = mappedQuality;

        if (!extraHighChanged) {
            VideoOptionsLayer::onApply(sender);
            // Restore UI selection if vanilla popped "No changes have been made." and stayed open.
            if (wantsExtraHigh) {
                m_textureQuality = ExtraHighManager::kVideoOptionsExtraHighQuality;
            }
            return;
        }

        // Persist the Extra High toggle & notify listeners before reload begins.
        mgr.setExtraHighEnabled(wantsExtraHigh);
        if (wantsExtraHigh) {
            mgr.setLoadingGuard(true);
        }

        // Determine whether any vanilla video setting also changed.
        // Verified from GeometryDash.exe 2.2091 (0x4CE1E0..0x4CE367):
        //   - m_availableResolutions holds CCString* objects (parsed via CCString::intValue).
        //   - "0025" = windowed (!m_fullscreen)
        //   - "0170" (borderless) and "0175" (borderless fix) are checked ONLY when m_fullscreen is true!
        bool vanillaChanged = false;
        if (gm) {
            int selectedRes = gm->m_resolution;
            if (m_availableResolutions &&
                m_currentResolution >= 0 &&
                static_cast<unsigned int>(m_currentResolution) < m_availableResolutions->count()) {
                if (auto* resStr = typeinfo_cast<CCString*>(
                        m_availableResolutions->objectAtIndex(m_currentResolution))) {
                    selectedRes = resStr->intValue();
                }
            }

            bool fullscreenChanged = (!gm->getGameVariable("0025")) != m_fullscreen;
            bool borderlessChanged = m_fullscreen && (gm->getGameVariable("0170") != m_borderless);
            bool fixChanged = m_fullscreen && (gm->getGameVariable("0175") != m_fix);
            bool resChanged = gm->m_resolution != selectedRes;
            bool texQualityChanged = gm->m_texQuality != mappedQuality;

            vanillaChanged = fullscreenChanged || borderlessChanged || fixChanged ||
                             resChanged || texQualityChanged;
        }

        if (!vanillaChanged && gm) {
            // Pure High <-> Extra High toggle: GD's own m_texQuality stays 3, so vanilla onApply
            // would display "No changes have been made." Force a full texture reload directly.
            gm->m_texQuality = mappedQuality;
            if (auto* director = CCDirector::sharedDirector()) {
                director->updateContentScale(static_cast<TextureQuality>(mappedQuality));
            }
            mgr.clearPendingTextureReload();
            gm->reloadAll(false, false, false, false, false);
            return;
        }

        // Other settings also changed (e.g. Auto/Low/Medium <-> Extra High, or resolution/fullscreen).
        // Mark pending texture reload so if GD's delayed reload helper sees prevLoadedQuality ==
        // newLoadedQuality (e.g. Auto-on-1080p <-> Extra High, or Windowed Res + High <-> Extra High)
        // and calls GameManager::queueReloadMenu, we upgrade it to a full GameManager::reloadAll!
        mgr.setPendingTextureReload(true);
        VideoOptionsLayer::onApply(sender);
    }
};

class $modify(ExtraHighTextureQualityGameManager, GameManager) {
    void dataLoaded(DS_Dictionary* dict) {
        GameManager::dataLoaded(dict);
        auto& mgr = ExtraHighManager::get();
        mgr.recordMainThreadId();
        mgr.loadSavedStateOnce();
        if (mgr.isExtraHighEnabled()) {
            m_texQuality = ExtraHighManager::kVanillaHighQuality;
        }
    }

    void reloadAll(bool switchingModes, bool toFullscreen, bool borderless, bool fix, bool unused) {
        auto& mgr = ExtraHighManager::get();
        mgr.clearPendingTextureReload();
        if (mgr.isExtraHighEnabled()) {
            m_texQuality = ExtraHighManager::kVanillaHighQuality;
            mgr.setLoadingGuard(true);
        }
        GameManager::reloadAll(switchingModes, toFullscreen, borderless, fix, unused);
    }

    void queueReloadMenu(bool p0) {
        if (ExtraHighManager::get().consumePendingTextureReload()) {
            this->reloadAll(false, false, false, false, false);
            return;
        }
        GameManager::queueReloadMenu(p0);
    }
};

class $modify(ExtraHighAppDelegate, AppDelegate) {
    void setupGLView() {
        auto& mgr = ExtraHighManager::get();
        mgr.recordMainThreadId();
        mgr.loadSavedStateOnce();
        if (mgr.isExtraHighEnabled()) {
            if (auto* gm = GameManager::sharedState()) {
                gm->m_texQuality = ExtraHighManager::kVanillaHighQuality;
            }
        }
        // Texture Loader has set up the search paths by now. Creating the window takes a while, so
        // the first textures are ready by the time the loading screen asks for them.
        extra_high_internal::startPredecodingStartupTextures();
        AppDelegate::setupGLView();
        // Async Load API copies the OpenGL function pointers in LoadingLayer::init, before our hook runs.
        extra_high_internal::prepareAsyncLoadMipmaps();
        mgr.refreshMaxTextureSize();
        ensureHighBaseQualityIfExtraHighActive();
    }
};

class $modify(ExtraHighLoadingLayer, LoadingLayer) {
    bool init(bool refresh) {
        auto& mgr = ExtraHighManager::get();
        mgr.recordMainThreadId();
        mgr.loadSavedStateOnce();
        mgr.refreshMaxTextureSize();
        ensureHighBaseQualityIfExtraHighActive();
        if (mgr.isExtraHighEnabled()) {
            mgr.setLoadingGuard(true);
        }
        extra_high_internal::prepareAsyncLoadMipmaps();
        return LoadingLayer::init(refresh);
    }

    void loadAssets() {
        // Asking OpenGL makes the driver finish all pending uploads, so only do it if necessary.
        (void)ExtraHighManager::get().getMaxSupportedTextureSize();
        ensureHighBaseQualityIfExtraHighActive();
        LoadingLayer::loadAssets();
    }
};

class $modify(ExtraHighMenuLayer, MenuLayer) {
    bool init() {
        extra_high_internal::purgeMoreIconsXuhdEntries();
        bool ok = MenuLayer::init();
        if (ok) {
            auto& mgr = ExtraHighManager::get();
            TexturePredecoder::get().stop();
            // Startup / reload finished cleanly: disarm crash-loop guard & clear any stale flag.
            mgr.setLoadingGuard(false);
            mgr.clearPendingTextureReload();
            if (mgr.consumeCrashGuardTripped()) {
                if (auto* notif = Notification::create(
                        "Extra High Quality was disabled after a crash during loading.",
                        NotificationIcon::Warning,
                        NOTIFICATION_LONG_TIME
                    )) {
                    notif->show();
                }
            } else if (mgr.isExtraHighEnabled() &&
                       !mgr.isPackPromptDismissed() &&
                       !mgr.hasAnyActiveXuhdPack()) {
                // One-time prompt on menu entry if Extra High is enabled without any active 8x pack.
                geode::queueInMainThread([]() {
                    auto& m = ExtraHighManager::get();
                    if (m.isExtraHighEnabled() && !m.isPackPromptDismissed() && !m.hasAnyActiveXuhdPack()) {
                        extra_high_internal::showPackDownloadPopup(true);
                    }
                });
            }
        }
        return ok;
    }
};
