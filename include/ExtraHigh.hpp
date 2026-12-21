#pragma once

#include <Geode/Result.hpp>
#include <Geode/loader/Event.hpp>
#include <filesystem>
#include <string>

namespace cocos2d {
    class CCTexture2D;
}

// Protect consumers that define GEODE_DEFINE_EVENT_EXPORTS (including numeric values such as 1)
// for their own mod API before including this header: only ExtraHighAPI.cpp defines
// SNIX_EXTRA_HIGH_DEFINE_EXPORTS.
#pragma push_macro("GEODE_DEFINE_EVENT_EXPORTS")
#ifndef SNIX_EXTRA_HIGH_DEFINE_EXPORTS
    #undef GEODE_DEFINE_EVENT_EXPORTS
#else
    #ifndef GEODE_DEFINE_EVENT_EXPORTS
        #define GEODE_DEFINE_EVENT_EXPORTS
    #endif
#endif

#include <Geode/loader/EventExport.hpp>

#pragma push_macro("MY_MOD_ID")
#undef MY_MOD_ID
#define MY_MOD_ID "snix.extra_high_quality"

#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wunused-function"
#elif defined(_MSC_VER)
    #pragma warning(push)
    #pragma warning(disable: 4505)
#endif

namespace extra_high {
    /// Dispatched whenever Extra High Quality mode is toggled on or off.
    /// Listener signature: `void(bool enabled)` or `geode::ListenerResult(bool enabled)`.
    class ExtraHighChangedEvent : public geode::Event<ExtraHighChangedEvent, bool(bool)> {
    public:
        using Event::Event;
    };

    /// Returns whether Extra High Quality (8x, -xuhd) mode is currently enabled.
    GEODE_EVENT_EXPORT(geode::Result<bool>, isExtraHighEnabled, (), ());

    /// Returns the effective content scale factor (8.0f when Extra High is enabled on High,
    /// otherwise CCDirector::get()->getContentScaleFactor()).
    GEODE_EVENT_EXPORT(geode::Result<float>, getEffectiveScaleFactor, (), ());

    /// Returns the active texture quality suffix ("-xuhd", "-uhd", "-hd", or "").
    GEODE_EVENT_EXPORT(geode::Result<std::string>, getQualitySuffix, (), ());

    /// Returns the per-texture scale multiplier registered for `texture` (2.0f for -xuhd textures,
    /// 1.0f for standard textures).
    GEODE_EVENT_EXPORT(
        geode::Result<float>,
        getTextureScaleMultiplier,
        (cocos2d::CCTexture2D* texture),
        (texture)
    );

    /// Registers or updates the per-texture scale multiplier for `texture`.
    /// Passing 1.0f unregisters the texture override. Multiplier must be positive and finite.
    GEODE_EVENT_EXPORT(
        geode::Result<>,
        setTextureScaleMultiplier,
        (cocos2d::CCTexture2D* texture, float multiplier),
        (texture, multiplier)
    );

    /// Returns the GPU's GL_MAX_TEXTURE_SIZE queried once the OpenGL context is ready (0 if unavailable).
    GEODE_EVENT_EXPORT(geode::Result<int>, getMaxSupportedTextureSize, (), ());

    /// Registers an additional directory to be searched for -xuhd assets when Extra High is active.
    /// Registered paths sit below user Texture Loader packs and above vanilla Resources/.
    GEODE_EVENT_EXPORT(
        geode::Result<>,
        registerExtraHighSearchPath,
        (std::filesystem::path const& path),
        (path)
    );

    /// Unregisters a directory previously added via `registerExtraHighSearchPath`.
    GEODE_EVENT_EXPORT(
        geode::Result<>,
        unregisterExtraHighSearchPath,
        (std::filesystem::path const& path),
        (path)
    );
}

#if defined(__clang__)
    #pragma clang diagnostic pop
#elif defined(_MSC_VER)
    #pragma warning(pop)
#endif

#undef MY_MOD_ID
#pragma pop_macro("MY_MOD_ID")

#pragma pop_macro("GEODE_DEFINE_EVENT_EXPORTS")
#include <Geode/loader/EventExport.hpp>
