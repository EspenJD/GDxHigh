#define SNIX_EXTRA_HIGH_DEFINE_EXPORTS
#include <ExtraHigh.hpp>

#include "ExtraHighManager.hpp"

#include <cmath>

using namespace geode::prelude;

Result<bool> extra_high::isExtraHighEnabled() {
    return Ok(ExtraHighManager::get().isExtraHighEnabled());
}

Result<float> extra_high::getEffectiveScaleFactor() {
    return Ok(ExtraHighManager::get().getEffectiveScaleFactor());
}

Result<std::string> extra_high::getQualitySuffix() {
    return Ok(ExtraHighManager::get().getQualitySuffix());
}

Result<float> extra_high::getTextureScaleMultiplier(cocos2d::CCTexture2D* texture) {
    if (!texture) {
        return Err("Texture pointer cannot be null");
    }
    return Ok(ExtraHighManager::get().getTextureScaleMultiplier(texture));
}

Result<> extra_high::setTextureScaleMultiplier(cocos2d::CCTexture2D* texture, float multiplier) {
    if (!texture) {
        return Err("Texture pointer cannot be null");
    }
    if (!std::isfinite(multiplier) || multiplier <= 0.0f) {
        return Err("Texture scale multiplier must be positive and finite");
    }
    ExtraHighManager::get().setTextureScaleMultiplier(texture, multiplier);
    return Ok();
}

Result<int> extra_high::getMaxSupportedTextureSize() {
    return Ok(ExtraHighManager::get().getMaxSupportedTextureSize());
}

Result<> extra_high::registerExtraHighSearchPath(std::filesystem::path const& path) {
    return ExtraHighManager::get().registerExtraHighSearchPath(path);
}

Result<> extra_high::unregisterExtraHighSearchPath(std::filesystem::path const& path) {
    return ExtraHighManager::get().unregisterExtraHighSearchPath(path);
}
