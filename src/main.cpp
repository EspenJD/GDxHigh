#include "ExtraHighManager.hpp"
#include "image/TexturePredecoder.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/utils/web.hpp>

using namespace geode::prelude;

$on_mod(Loaded) {
    // Runs during early-load before AppDelegate::setupGLView, GameManager, CCDirector, or OpenGL
    // exist. Only initialize mod-local state, setting listeners, and vtable destructor hooks here!
    auto& mgr = ExtraHighManager::get();
    mgr.recordMainThreadId();
    mgr.loadSavedStateOnce();

    listenForSettingChanges<bool>("log-xuhd-loads", [](bool value) {
        ExtraHighManager::get().setLoggingEnabled(value);
    });
    listenForSettingChanges<bool>("xuhd-mipmaps", [](bool value) {
        ExtraHighManager::get().setMipmapsEnabled(value);
    });
    ButtonSettingPressedEventV3(Mod::get(), "pack-actions").listen([](std::string_view buttonKey) {
        if (buttonKey == "download") {
            extra_high_internal::showPackDownloadPopup(false);
        } else if (buttonKey == "github") {
            geode::utils::web::openLinkInBrowser(extra_high_internal::kGitHubReleasesPageUrl);
        }
    }).leak();

    extra_high_internal::installDeletingDestructorHooks();
    extra_high_internal::installCoreInteropHooks();

    if (mgr.isExtraHighEnabled()) {
        log::info("[ExtraHigh] Extra High (8x, -xuhd) mode enabled; will activate during startup");
    }
}

$on_game(ModsLoaded) {
    extra_high_internal::installModInteropHooks();
}

$on_game(TexturesUnloaded) {
    ExtraHighManager::get().clearRuntimeCaches();
    if (auto* fu = CCFileUtils::sharedFileUtils()) {
        fu->purgeCachedEntries();
    }
    // The loading screen comes next. Stops (and frees) whatever is left if Extra High is off.
    extra_high_internal::startPredecodingStartupTextures();
}

$on_game(Exiting) {
    // Ensure a clean user exit during startup or reload never trips the crash-loop guard.
    ExtraHighManager::get().setLoadingGuard(false);
    TexturePredecoder::get().stop();
    extra_high_internal::cancelActivePackDownload();
}
