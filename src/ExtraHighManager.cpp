#include "ExtraHighManager.hpp"
#include <ExtraHigh.hpp>

#include <Geode/loader/Dirs.hpp>
#include <asp/fs/std.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>

#ifdef GEODE_IS_WINDOWS
    #include <Windows.h>
#endif

using namespace geode::prelude;

namespace {
    thread_local bool s_bypassXuhdResolution = false;

    std::string toLowerAscii(std::string_view sv) {
        std::string out;
        out.reserve(sv.size());
        for (unsigned char c : sv) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        return out;
    }

    bool endsWithCaseInsensitive(std::string_view str, std::string_view suffix) {
        if (str.size() < suffix.size()) return false;
        size_t offset = str.size() - suffix.size();
        for (size_t i = 0; i < suffix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(str[offset + i])) !=
                std::tolower(static_cast<unsigned char>(suffix[i]))) {
                return false;
            }
        }
        return true;
    }

    // File buffers may be passed around with a terminating NUL counted in their size.
    std::string_view trimTrailingNuls(std::string_view sv) {
        while (!sv.empty() && sv.back() == '\0') sv.remove_suffix(1);
        return sv;
    }

    // Finds the index of the extension dot in the filename part, or npos if none.
    size_t findExtensionDot(std::string_view path) {
        size_t slash = path.find_last_of("/\\");
        size_t dot = path.find_last_of('.');
        if (dot == std::string_view::npos) return std::string_view::npos;
        if (slash != std::string_view::npos && dot <= slash + 1) return std::string_view::npos;
        if (dot == 0) return std::string_view::npos;
        return dot;
    }

    uint16_t readBE16(uint8_t const* p) {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    }

    uint32_t readBE32(uint8_t const* p) {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    }

    uint16_t readLE16(uint8_t const* p) {
        return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    }

    uint32_t readLE24(uint8_t const* p) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16);
    }

    uint32_t readLE32(uint8_t const* p) {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }

    bool probePngDimensions(std::ifstream& file, uint32_t& outW, uint32_t& outH) {
        std::array<uint8_t, 24> hdr{};
        file.seekg(0, std::ios::beg);
        if (!file.read(reinterpret_cast<char*>(hdr.data()), hdr.size())) return false;
        static constexpr std::array<uint8_t, 8> kPngSig = {
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
        };
        if (!std::equal(kPngSig.begin(), kPngSig.end(), hdr.begin())) return false;
        if (hdr[12] != 'I' || hdr[13] != 'H' || hdr[14] != 'D' || hdr[15] != 'R') return false;
        outW = readBE32(hdr.data() + 16);
        outH = readBE32(hdr.data() + 20);
        return outW > 0 && outH > 0;
    }

    bool probeJpegDimensions(std::ifstream& file, uint32_t& outW, uint32_t& outH) {
        file.seekg(0, std::ios::beg);
        uint8_t soi[2]{};
        if (!file.read(reinterpret_cast<char*>(soi), 2)) return false;
        if (soi[0] != 0xFF || soi[1] != 0xD8) return false;

        while (file.good()) {
            int b = file.get();
            if (b == EOF) return false;
            if (b != 0xFF) continue;

            int marker = file.get();
            while (marker == 0xFF) {
                marker = file.get();
            }
            if (marker == EOF) return false;

            if (marker == 0xD8 || marker == 0xD9 || marker == 0x01 ||
                (marker >= 0xD0 && marker <= 0xD7)) {
                if (marker == 0xD9) return false;
                continue;
            }
            if (marker == 0xDA) {
                return false;
            }

            uint8_t lenBytes[2]{};
            if (!file.read(reinterpret_cast<char*>(lenBytes), 2)) return false;
            uint16_t segLen = readBE16(lenBytes);
            if (segLen < 2) return false;

            bool isSof = (marker >= 0xC0 && marker <= 0xCF) &&
                         marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
            if (isSof) {
                if (segLen < 7) return false;
                uint8_t sof[5]{};
                if (!file.read(reinterpret_cast<char*>(sof), 5)) return false;
                outH = readBE16(sof + 1);
                outW = readBE16(sof + 3);
                return outW > 0 && outH > 0;
            }

            file.seekg(static_cast<std::streamoff>(segLen - 2), std::ios::cur);
        }
        return false;
    }

    bool probeWebpDimensions(std::ifstream& file, uint32_t& outW, uint32_t& outH) {
        std::array<uint8_t, 30> hdr{};
        file.seekg(0, std::ios::beg);
        file.read(reinterpret_cast<char*>(hdr.data()), hdr.size());
        auto n = file.gcount();
        if (n < 26) return false;

        if (hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
            hdr[8] != 'W' || hdr[9] != 'E' || hdr[10] != 'B' || hdr[11] != 'P') {
            return false;
        }

        if (hdr[12] == 'V' && hdr[13] == 'P' && hdr[14] == '8' && hdr[15] == 'X') {
            if (n < 30) return false;
            outW = readLE24(hdr.data() + 24) + 1;
            outH = readLE24(hdr.data() + 27) + 1;
            return outW > 0 && outH > 0;
        }
        if (hdr[12] == 'V' && hdr[13] == 'P' && hdr[14] == '8' && hdr[15] == 'L') {
            if (hdr[20] != 0x2F) return false;
            uint32_t bits = readLE32(hdr.data() + 21);
            outW = (bits & 0x3FFF) + 1;
            outH = ((bits >> 14) & 0x3FFF) + 1;
            return outW > 0 && outH > 0;
        }
        if (hdr[12] == 'V' && hdr[13] == 'P' && hdr[14] == '8' && hdr[15] == ' ') {
            if (n < 30) return false;
            if (hdr[23] != 0x9D || hdr[24] != 0x01 || hdr[25] != 0x2A) return false;
            outW = readLE16(hdr.data() + 26) & 0x3FFF;
            outH = readLE16(hdr.data() + 28) & 0x3FFF;
            return outW > 0 && outH > 0;
        }

        return false;
    }

    std::string decodeXmlEntities(std::string_view input) {
        std::string out;
        out.reserve(input.size());
        for (size_t i = 0; i < input.size(); ++i) {
            if (input[i] != '&') {
                out.push_back(input[i]);
                continue;
            }
            size_t semi = input.find(';', i + 1);
            if (semi == std::string_view::npos || semi - i > 12) {
                out.push_back(input[i]);
                continue;
            }
            std::string_view ent = input.substr(i + 1, semi - i - 1);
            if (ent == "amp") {
                out.push_back('&');
                i = semi;
            } else if (ent == "lt") {
                out.push_back('<');
                i = semi;
            } else if (ent == "gt") {
                out.push_back('>');
                i = semi;
            } else if (ent == "quot") {
                out.push_back('"');
                i = semi;
            } else if (ent == "apos") {
                out.push_back('\'');
                i = semi;
            } else if (!ent.empty() && ent[0] == '#') {
                uint32_t cp = 0;
                bool ok = false;
                if (ent.size() >= 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                    char* endPtr = nullptr;
                    std::string hexStr(ent.substr(2));
                    unsigned long val = std::strtoul(hexStr.c_str(), &endPtr, 16);
                    if (endPtr && *endPtr == '\0' && val > 0 && val <= 0x10FFFF) {
                        cp = static_cast<uint32_t>(val);
                        ok = true;
                    }
                } else if (ent.size() >= 2) {
                    char* endPtr = nullptr;
                    std::string decStr(ent.substr(1));
                    unsigned long val = std::strtoul(decStr.c_str(), &endPtr, 10);
                    if (endPtr && *endPtr == '\0' && val > 0 && val <= 0x10FFFF) {
                        cp = static_cast<uint32_t>(val);
                        ok = true;
                    }
                }
                if (ok) {
                    if (cp < 0x80) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    i = semi;
                } else {
                    out.push_back(input[i]);
                }
            } else {
                out.push_back(input[i]);
            }
        }
        return out;
    }

    // Minimal, exact XML plist walker to find the <string> value of `metadata.textureFileName`
    // anywhere in the file (handling arbitrary indentation, comments, and XML entities).
    ExtraHighManager::PlistTexMetaResult parsePlistMetadataTexture(std::string_view xml) {
        using Status = ExtraHighManager::PlistTexMetaStatus;
        if (xml.find("<plist") == std::string_view::npos ||
            xml.find("<dict") == std::string_view::npos) {
            return {Status::ParseError, {}};
        }

        auto skipWsAndComments = [&](size_t& pos) {
            while (pos < xml.size()) {
                while (pos < xml.size() && std::isspace(static_cast<unsigned char>(xml[pos]))) {
                    ++pos;
                }
                if (pos + 4 <= xml.size() && xml.substr(pos, 4) == "<!--") {
                    size_t end = xml.find("-->", pos + 4);
                    if (end == std::string_view::npos) {
                        pos = xml.size();
                        return;
                    }
                    pos = end + 3;
                    continue;
                }
                break;
            }
        };

        auto findMatchingDictEnd = [&](size_t openTagEnd) -> size_t {
            int depth = 1;
            size_t p = openTagEnd;
            while (p < xml.size() && depth > 0) {
                size_t lt = xml.find('<', p);
                if (lt == std::string_view::npos) return std::string_view::npos;
                if (lt + 4 <= xml.size() && xml.substr(lt, 4) == "<!--") {
                    size_t cEnd = xml.find("-->", lt + 4);
                    if (cEnd == std::string_view::npos) return std::string_view::npos;
                    p = cEnd + 3;
                    continue;
                }
                if (lt + 7 <= xml.size() && xml.substr(lt, 7) == "</dict>") {
                    --depth;
                    if (depth == 0) return lt;
                    p = lt + 7;
                    continue;
                }
                if (lt + 5 <= xml.size() && xml.substr(lt, 5) == "<dict") {
                    size_t gt = xml.find('>', lt + 5);
                    if (gt == std::string_view::npos) return std::string_view::npos;
                    if (gt > lt && xml[gt - 1] != '/') {
                        ++depth;
                    }
                    p = gt + 1;
                    continue;
                }
                p = lt + 1;
            }
            return std::string_view::npos;
        };

        // Locate <key>metadata</key> -> <dict> ... </dict>
        size_t searchPos = 0;
        std::string_view metaSlice;
        while (searchPos < xml.size()) {
            size_t kPos = xml.find("<key>", searchPos);
            if (kPos == std::string_view::npos) break;
            size_t kEnd = xml.find("</key>", kPos + 5);
            if (kEnd == std::string_view::npos) return {Status::ParseError, {}};

            std::string keyText = decodeXmlEntities(xml.substr(kPos + 5, kEnd - (kPos + 5)));
            size_t valPos = kEnd + 6;
            skipWsAndComments(valPos);

            if (keyText == "metadata") {
                if (valPos + 5 <= xml.size() && xml.substr(valPos, 5) == "<dict") {
                    size_t gt = xml.find('>', valPos + 5);
                    if (gt == std::string_view::npos) return {Status::ParseError, {}};
                    if (xml[gt - 1] == '/') {
                        return {Status::Absent, {}};
                    }
                    size_t dictEnd = findMatchingDictEnd(gt + 1);
                    if (dictEnd == std::string_view::npos) return {Status::ParseError, {}};
                    metaSlice = xml.substr(gt + 1, dictEnd - (gt + 1));
                    break;
                }
            }
            searchPos = valPos;
        }

        if (metaSlice.empty()) {
            // Valid plist XML without a metadata dict -> textureFileName is absent.
            return {Status::Absent, {}};
        }

        // Scan keys inside metadataSlice for textureFileName
        size_t mPos = 0;
        while (mPos < metaSlice.size()) {
            size_t kPos = metaSlice.find("<key>", mPos);
            if (kPos == std::string_view::npos) break;
            size_t kEnd = metaSlice.find("</key>", kPos + 5);
            if (kEnd == std::string_view::npos) return {Status::ParseError, {}};

            std::string keyText = decodeXmlEntities(metaSlice.substr(kPos + 5, kEnd - (kPos + 5)));
            size_t vPos = kEnd + 6;
            while (vPos < metaSlice.size() && std::isspace(static_cast<unsigned char>(metaSlice[vPos]))) {
                ++vPos;
            }
            if (keyText == "textureFileName") {
                if (vPos + 8 <= metaSlice.size() && metaSlice.substr(vPos, 8) == "<string>") {
                    size_t sEnd = metaSlice.find("</string>", vPos + 8);
                    if (sEnd == std::string_view::npos) return {Status::ParseError, {}};
                    std::string decoded = decodeXmlEntities(
                        metaSlice.substr(vPos + 8, sEnd - (vPos + 8))
                    );
                    if (decoded.empty()) {
                        return {Status::Absent, {}};
                    }
                    return {Status::Found, std::move(decoded)};
                }
                if (vPos + 9 <= metaSlice.size() && metaSlice.substr(vPos, 9) == "<string/>") {
                    return {Status::Absent, {}};
                }
                return {Status::ParseError, {}};
            }
            mPos = vPos;
        }

        return {Status::Absent, {}};
    }

    std::string canonicalComparePath(std::string_view path) {
        std::string out = toLowerAscii(path);
        std::replace(out.begin(), out.end(), '\\', '/');
        std::string collapsed;
        collapsed.reserve(out.size());
        for (size_t i = 0; i < out.size(); ++i) {
            if (out[i] == '/' && i > 0 && out[i - 1] == '/' && i != 1) {
                continue;
            }
            collapsed.push_back(out[i]);
        }
        while (collapsed.size() > 1 && collapsed.back() == '/') {
            collapsed.pop_back();
        }
        return collapsed;
    }

    std::string const& getVanillaResourcesCanonicalPath() {
        static std::string const* cached = [] {
            std::string path;
            if (auto stdDir = (dirs::getGameDir() / "Resources").toStdPath()) {
                path = canonicalComparePath(ExtraHighManager::normalizeSearchPath(*stdDir));
            }
            return new std::string(std::move(path));
        }();
        return *cached;
    }
}

ExtraHighManager::ScopedBypassXuhdResolution::ScopedBypassXuhdResolution()
    : m_previous(s_bypassXuhdResolution) {
    s_bypassXuhdResolution = true;
}

ExtraHighManager::ScopedBypassXuhdResolution::~ScopedBypassXuhdResolution() {
    s_bypassXuhdResolution = m_previous;
}

bool ExtraHighManager::isXuhdResolutionBypassed() {
    return s_bypassXuhdResolution;
}

ExtraHighManager& ExtraHighManager::get() {
    static ExtraHighManager* instance = new ExtraHighManager();
    return *instance;
}

void ExtraHighManager::recordMainThreadId() {
    if (!m_mainThreadRecorded.load(std::memory_order_acquire)) {
        m_mainThreadId = std::this_thread::get_id();
        m_mainThreadRecorded.store(true, std::memory_order_release);
    }
}

bool ExtraHighManager::isMainThread() const {
    if (!m_mainThreadRecorded.load(std::memory_order_acquire)) {
        return true;
    }
    return std::this_thread::get_id() == m_mainThreadId;
}

void ExtraHighManager::loadSavedStateOnce() {
    bool expected = false;
    if (!m_stateLoaded.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    auto* mod = Mod::get();
    bool saved = mod->getSavedValue<bool>("extra-high", false);
    bool crashedWhileLoading = mod->getSavedValue<bool>("extra-high-loading", false);

    if (saved && crashedWhileLoading) {
        log::warn(
            "[ExtraHigh] Previous session crashed while loading in Extra High mode; "
            "automatically disabling Extra High to prevent a boot loop."
        );
        saved = false;
        m_crashGuardTripped.store(true, std::memory_order_release);
        mod->setSavedValue("extra-high", false);
        mod->setSavedValue("extra-high-loading", false);
        (void)mod->saveData();
    } else if (crashedWhileLoading) {
        mod->setSavedValue("extra-high-loading", false);
        (void)mod->saveData();
    }

    m_enabled.store(saved, std::memory_order_release);
    m_loggingEnabled.store(
        mod->getSettingValue<bool>("log-xuhd-loads"),
        std::memory_order_release
    );
    m_mipmapsEnabled.store(
        mod->getSettingValue<bool>("xuhd-mipmaps"),
        std::memory_order_release
    );
    m_packPromptDismissed.store(
        mod->getSavedValue<bool>("dismissed-pack-prompt", false),
        std::memory_order_release
    );

    std::string savedPack = mod->getSavedValue<std::string>("managed-pack-path", "");
    if (!savedPack.empty()) {
        std::error_code ec;
        auto nativePath = toNativePath(savedPack);
        if (std::filesystem::is_directory(nativePath, ec) && !ec) {
            std::lock_guard lock(m_searchPathMutex);
            m_managedPackPath = normalizeSearchPath(nativePath);
            log::info("[ExtraHigh] Loaded managed 8x pack path: {}", m_managedPackPath);
        } else {
            log::info("[ExtraHigh] Previously managed 8x pack folder no longer exists; clearing saved path.");
            mod->setSavedValue("managed-pack-path", std::string{});
            (void)mod->saveData();
        }
    }
}

bool ExtraHighManager::isExtraHighEnabled() const {
    return m_enabled.load(std::memory_order_acquire);
}

void ExtraHighManager::setExtraHighEnabled(bool enabled) {
    auto* mod = Mod::get();
    mod->setSavedValue("extra-high", enabled);
    if (!enabled) {
        m_loadingGuardActive.store(false, std::memory_order_release);
        mod->setSavedValue("extra-high-loading", false);
    }
    (void)mod->saveData();

    bool prev = m_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
        m_reloadGeneration.fetch_add(1, std::memory_order_acq_rel);
        clearGpuFitCache();
        if (isMainThread()) {
            if (auto* fu = CCFileUtils::sharedFileUtils()) {
                fu->purgeCachedEntries();
            }
        }
        log::info(
            "[ExtraHigh] Texture quality mode changed: {}",
            enabled ? "Extra High (8x, -xuhd)" : "Standard"
        );
        extra_high::ExtraHighChangedEvent().send(enabled);
    }
}

void ExtraHighManager::updateCachedBaseScaleFactor(float scaleFactor) {
    if (std::isfinite(scaleFactor) && scaleFactor > 0.0f) {
        m_cachedBaseScaleFactor.store(scaleFactor, std::memory_order_release);
    }
}

float ExtraHighManager::getCachedBaseScaleFactor() const {
    return m_cachedBaseScaleFactor.load(std::memory_order_acquire);
}

bool ExtraHighManager::isExtraHighActiveForScaling() const {
    return isExtraHighEnabled() && getCachedBaseScaleFactor() >= 3.5f;
}

void ExtraHighManager::setLoadingGuard(bool active) {
    bool prev = m_loadingGuardActive.exchange(active, std::memory_order_acq_rel);
    if (prev != active) {
        auto* mod = Mod::get();
        mod->setSavedValue("extra-high-loading", active);
        (void)mod->saveData();
    }
}

bool ExtraHighManager::consumeCrashGuardTripped() {
    return m_crashGuardTripped.exchange(false, std::memory_order_acq_rel);
}

float ExtraHighManager::getEffectiveScaleFactor() const {
    float baseScale = getCachedBaseScaleFactor();
    if (isMainThread()) {
        if (auto* director = CCDirector::sharedDirector()) {
            baseScale = director->getContentScaleFactor();
        }
    }
    if (isExtraHighEnabled() && baseScale >= 3.5f) {
        return baseScale * kExtraHighMultiplier;
    }
    return baseScale;
}

std::string ExtraHighManager::getQualitySuffix() const {
    float baseScale = getCachedBaseScaleFactor();
    if (isMainThread()) {
        if (auto* director = CCDirector::sharedDirector()) {
            baseScale = director->getContentScaleFactor();
        }
    }
    if (isExtraHighEnabled() && baseScale >= 3.5f) {
        return "-xuhd";
    }
    if (baseScale >= 3.5f) {
        return "-uhd";
    }
    if (baseScale >= 1.5f) {
        return "-hd";
    }
    return "";
}

bool ExtraHighManager::isLoggingEnabled() const {
    return m_loggingEnabled.load(std::memory_order_relaxed);
}

void ExtraHighManager::setLoggingEnabled(bool enabled) {
    m_loggingEnabled.store(enabled, std::memory_order_relaxed);
}

bool ExtraHighManager::areMipmapsEnabled() const {
    return m_mipmapsEnabled.load(std::memory_order_relaxed);
}

void ExtraHighManager::setMipmapsEnabled(bool enabled) {
    m_mipmapsEnabled.store(enabled, std::memory_order_relaxed);
}

void ExtraHighManager::setPendingTextureReload(bool pending) {
    m_pendingTextureReload.store(pending, std::memory_order_release);
}

bool ExtraHighManager::consumePendingTextureReload() {
    return m_pendingTextureReload.exchange(false, std::memory_order_acq_rel);
}

void ExtraHighManager::clearPendingTextureReload() {
    m_pendingTextureReload.store(false, std::memory_order_release);
}

float ExtraHighManager::getTextureScaleMultiplier(CCTexture2D* texture) const {
    if (!texture) return 1.0f;
    if (m_taggedTextureCount.load(std::memory_order_acquire) == 0) {
        return 1.0f;
    }
    std::shared_lock lock(m_textureMutex);
    auto it = m_textureScales.find(texture);
    return it != m_textureScales.end() ? it->second : 1.0f;
}

void ExtraHighManager::setTextureScaleMultiplier(CCTexture2D* texture, float multiplier) {
    if (!texture) return;
    if (!std::isfinite(multiplier) || multiplier <= 0.0f) return;

    std::unique_lock lock(m_textureMutex);
    if (std::fabs(multiplier - 1.0f) < 1e-5f) {
        m_textureScales.erase(texture);
    } else {
        m_textureScales[texture] = multiplier;
    }
    m_taggedTextureCount.store(m_textureScales.size(), std::memory_order_release);
}

void ExtraHighManager::removeTexture(CCTexture2D* texture) {
    if (!texture) return;
    if (m_taggedTextureCount.load(std::memory_order_acquire) == 0) return;

    std::unique_lock lock(m_textureMutex);
    if (m_textureScales.erase(texture) > 0) {
        m_taggedTextureCount.store(m_textureScales.size(), std::memory_order_release);
    }
}

float ExtraHighManager::getImageScaleMultiplier(CCImage* image) const {
    if (!image) return 1.0f;
    std::lock_guard lock(m_imageMutex);
    auto it = m_imageScales.find(image);
    return it != m_imageScales.end() ? it->second : 1.0f;
}

void ExtraHighManager::setImageScaleMultiplier(CCImage* image, float multiplier) {
    if (!image) return;
    std::lock_guard lock(m_imageMutex);
    if (std::fabs(multiplier - 1.0f) < 1e-5f) {
        m_imageScales.erase(image);
    } else {
        m_imageScales[image] = multiplier;
    }
}

void ExtraHighManager::removeImage(CCImage* image) {
    if (!image) return;
    std::lock_guard lock(m_imageMutex);
    m_imageScales.erase(image);
}

void ExtraHighManager::recordAsyncProvenance(std::string const& fullPath, float multiplier) {
    if (fullPath.empty()) return;
    uint64_t gen = m_reloadGeneration.load(std::memory_order_acquire);
    std::lock_guard lock(m_asyncProvMutex);
    auto& entry = m_asyncProvenance[fullPath];
    entry.multiplier = multiplier;
    entry.generation = gen;
    ++entry.pendingCount;
}

std::optional<float> ExtraHighManager::consumeAsyncProvenance(std::string const& fullPath) {
    if (fullPath.empty()) return std::nullopt;
    std::lock_guard lock(m_asyncProvMutex);
    auto it = m_asyncProvenance.find(fullPath);
    if (it == m_asyncProvenance.end()) {
        return std::nullopt;
    }
    float mult = it->second.multiplier;
    if (it->second.pendingCount <= 1) {
        m_asyncProvenance.erase(it);
    } else {
        --it->second.pendingCount;
    }
    return mult;
}

int ExtraHighManager::refreshMaxTextureSize() {
    if (!isMainThread()) {
        return m_maxTextureSize.load(std::memory_order_acquire);
    }

    auto* director = CCDirector::sharedDirector();
    if (!director || !director->getOpenGLView()) {
        return m_maxTextureSize.load(std::memory_order_acquire);
    }

    GLint maxSize = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxSize);
    if (maxSize <= 0) {
        if (auto* cfg = CCConfiguration::sharedConfiguration()) {
            maxSize = cfg->getMaxTextureSize();
        }
    }

    if (maxSize > 0) {
        int prev = m_maxTextureSize.exchange(static_cast<int>(maxSize), std::memory_order_acq_rel);
        if (prev != static_cast<int>(maxSize) && isLoggingEnabled()) {
            log::info("[ExtraHigh] Detected GPU GL_MAX_TEXTURE_SIZE = {}", maxSize);
        }
    }
    return m_maxTextureSize.load(std::memory_order_acquire);
}

int ExtraHighManager::getMaxSupportedTextureSize() {
    int cached = m_maxTextureSize.load(std::memory_order_acquire);
    if (cached > 0) return cached;
    return refreshMaxTextureSize();
}

ExtraHighManager::GpuFitStatus ExtraHighManager::evaluateTextureGpuFit(std::string const& fullPath) {
    if (fullPath.empty()) return GpuFitStatus::Unreadable;

    {
        std::lock_guard lock(m_gpuCacheMutex);
        if (m_decodeFailedPaths.contains(fullPath)) {
            return GpuFitStatus::Unreadable;
        }
        auto it = m_textureFitsCache.find(fullPath);
        if (it != m_textureFitsCache.end()) {
            return it->second;
        }
    }

    uint32_t width = 0;
    uint32_t height = 0;
    if (!probeImageDimensions(fullPath, width, height)) {
        log::warn(
            "[ExtraHigh] Unable to read image dimensions for '{}'; rejecting -xuhd candidate",
            fullPath
        );
        return GpuFitStatus::Unreadable;
    }

    int maxSize = getMaxSupportedTextureSize();
    if (maxSize <= 0) {
        return GpuFitStatus::LimitUnknown;
    }

    GpuFitStatus status = GpuFitStatus::Fits;
    if (width > static_cast<uint32_t>(maxSize) || height > static_cast<uint32_t>(maxSize)) {
        status = GpuFitStatus::Oversized;
        log::warn(
            "[ExtraHigh] Texture '{}' ({}x{}) exceeds GPU GL_MAX_TEXTURE_SIZE ({}); falling back to High (-uhd)",
            fullPath, width, height, maxSize
        );
    }

    {
        std::lock_guard lock(m_gpuCacheMutex);
        m_textureFitsCache[fullPath] = status;
    }
    return status;
}

bool ExtraHighManager::isTextureUsableForXuhd(std::string const& fullPath) {
    auto status = evaluateTextureGpuFit(fullPath);
    return status == GpuFitStatus::Fits || status == GpuFitStatus::LimitUnknown;
}

void ExtraHighManager::markTextureUnreadable(std::string const& fullPath) {
    if (fullPath.empty()) return;
    std::lock_guard lock(m_gpuCacheMutex);
    m_textureFitsCache.erase(fullPath);
    m_decodeFailedPaths.insert(fullPath);
    clearDescriptorPairingsLocked();
}

void ExtraHighManager::invalidateGpuFitCache(std::string const& fullPath) {
    if (fullPath.empty()) return;
    std::lock_guard lock(m_gpuCacheMutex);
    m_textureFitsCache.erase(fullPath);
    m_decodeFailedPaths.erase(fullPath);
    clearDescriptorPairingsLocked();
}

void ExtraHighManager::clearGpuFitCache() {
    std::lock_guard lock(m_gpuCacheMutex);
    m_textureFitsCache.clear();
    m_decodeFailedPaths.clear();
    clearDescriptorPairingsLocked();
}

bool ExtraHighManager::isMaxTextureSizeKnown() const {
    return m_maxTextureSize.load(std::memory_order_acquire) > 0;
}

void ExtraHighManager::clearDescriptorPairingsLocked() {
    m_descriptorPairings.clear();
    ++m_descriptorCacheEpoch;
}

uint64_t ExtraHighManager::descriptorCacheEpoch() const {
    std::lock_guard lock(m_gpuCacheMutex);
    return m_descriptorCacheEpoch;
}

std::optional<std::string> ExtraHighManager::findDescriptorPairing(
    std::string const& key,
    size_t searchPathHash
) const {
    std::lock_guard lock(m_gpuCacheMutex);
    auto it = m_descriptorPairings.find(key);
    if (it == m_descriptorPairings.end() || it->second.searchPathHash != searchPathHash) {
        return std::nullopt;
    }
    return it->second.texturePath;
}

void ExtraHighManager::storeDescriptorPairing(
    std::string const& key,
    size_t searchPathHash,
    std::string texturePath,
    uint64_t epoch
) {
    std::lock_guard lock(m_gpuCacheMutex);
    if (epoch != m_descriptorCacheEpoch) return;
    m_descriptorPairings[key] = {searchPathHash, std::move(texturePath)};
}

size_t ExtraHighManager::hashSearchPaths(std::vector<SearchCandidate> const& paths) {
    size_t hash = paths.size();
    for (auto const& path : paths) {
        size_t const item = std::hash<std::string_view>{}(path.path) + (path.isExtraApiPath ? 1 : 0);
        hash ^= item + 0x9E3779B97F4A7C15ull + (hash << 6) + (hash >> 2);
    }
    return hash;
}

void ExtraHighManager::rememberXuhdPlistContents(PlistTexMetaResult const& meta) {
    if (meta.contentSize == 0) return;
    std::lock_guard lock(m_plistContentsMutex);
    m_xuhdPlistContents[meta.contentSize].insert(meta.contentHash);
}

bool ExtraHighManager::isKnownXuhdPlistContents(void const* data, size_t size) const {
    if (!data || size == 0) return false;
    auto const contents = trimTrailingNuls({static_cast<char const*>(data), size});
    {
        // Compare sizes first, so other plists are not hashed at all.
        std::lock_guard lock(m_plistContentsMutex);
        if (!m_xuhdPlistContents.contains(contents.size())) return false;
    }
    size_t const hash = std::hash<std::string_view>{}(contents);
    std::lock_guard lock(m_plistContentsMutex);
    auto it = m_xuhdPlistContents.find(contents.size());
    return it != m_xuhdPlistContents.end() && it->second.contains(hash);
}

Result<> ExtraHighManager::registerExtraHighSearchPath(std::filesystem::path const& path) {
    if (path.empty()) {
        return Err("Search path cannot be empty");
    }

    std::string normalized = normalizeSearchPath(path);
    std::string cmpTarget = canonicalComparePath(normalized);

    {
        std::lock_guard lock(m_searchPathMutex);
        for (auto const& existing : m_extraSearchPaths) {
            if (canonicalComparePath(existing) == cmpTarget) {
                return Ok();
            }
        }
        m_extraSearchPaths.push_back(normalized);
    }

    clearGpuFitCache();
    if (isMainThread()) {
        if (auto* fu = CCFileUtils::sharedFileUtils()) {
            fu->purgeCachedEntries();
        }
    }
    if (isLoggingEnabled()) {
        log::info("[ExtraHigh] Registered Extra High search path: {}", normalized);
    }
    return Ok();
}

Result<> ExtraHighManager::unregisterExtraHighSearchPath(std::filesystem::path const& path) {
    if (path.empty()) {
        return Err("Search path cannot be empty");
    }

    std::string normalized = normalizeSearchPath(path);
    std::string cmpTarget = canonicalComparePath(normalized);
    bool removed = false;

    {
        std::lock_guard lock(m_searchPathMutex);
        auto it = std::remove_if(
            m_extraSearchPaths.begin(),
            m_extraSearchPaths.end(),
            [&](std::string const& existing) {
                return canonicalComparePath(existing) == cmpTarget;
            }
        );
        if (it != m_extraSearchPaths.end()) {
            m_extraSearchPaths.erase(it, m_extraSearchPaths.end());
            removed = true;
        }
    }

    if (removed) {
        clearGpuFitCache();
        if (isMainThread()) {
            if (auto* fu = CCFileUtils::sharedFileUtils()) {
                fu->purgeCachedEntries();
            }
        }
        if (isLoggingEnabled()) {
            log::info("[ExtraHigh] Unregistered Extra High search path: {}", normalized);
        }
    }
    return Ok();
}

std::vector<std::string> ExtraHighManager::getExtraSearchPaths() const {
    std::lock_guard lock(m_searchPathMutex);
    return m_extraSearchPaths;
}

void ExtraHighManager::setManagedPackPath(std::filesystem::path const& path) {
    if (path.empty()) return;
    std::string normalized = normalizeSearchPath(path);
    {
        std::lock_guard lock(m_searchPathMutex);
        m_managedPackPath = normalized;
    }
    m_packPromptDismissed.store(false, std::memory_order_release);
    auto* mod = Mod::get();
    mod->setSavedValue("managed-pack-path", normalized);
    mod->setSavedValue("dismissed-pack-prompt", false);
    (void)mod->saveData();

    clearGpuFitCache();
    if (isMainThread()) {
        if (auto* fu = CCFileUtils::sharedFileUtils()) {
            fu->purgeCachedEntries();
        }
    }
    log::info("[ExtraHigh] Registered managed 8x pack path: {}", normalized);
}

void ExtraHighManager::clearManagedPackPath() {
    {
        std::lock_guard lock(m_searchPathMutex);
        m_managedPackPath.clear();
    }
    auto* mod = Mod::get();
    mod->setSavedValue("managed-pack-path", std::string{});
    (void)mod->saveData();
    clearGpuFitCache();
    if (isMainThread()) {
        if (auto* fu = CCFileUtils::sharedFileUtils()) {
            fu->purgeCachedEntries();
        }
    }
}

std::string ExtraHighManager::getManagedPackPath() const {
    std::lock_guard lock(m_searchPathMutex);
    return m_managedPackPath;
}

bool ExtraHighManager::isPackPromptDismissed() const {
    return m_packPromptDismissed.load(std::memory_order_acquire);
}

void ExtraHighManager::setPackPromptDismissed(bool dismissed) {
    m_packPromptDismissed.store(dismissed, std::memory_order_release);
    auto* mod = Mod::get();
    mod->setSavedValue("dismissed-pack-prompt", dismissed);
    (void)mod->saveData();
}

bool ExtraHighManager::hasAnyActiveXuhdPack(CCFileUtils* fu) const {
    if (!fu) {
        fu = CCFileUtils::sharedFileUtils();
    }
    if (!fu) return false;

    static constexpr char const* kProbeAssets[] = {
        "GJ_GameSheet-xuhd.png",
        "GJ_GameSheet02-xuhd.png",
        "GJ_GameSheet03-xuhd.png",
        "GJ_LaunchSheet-xuhd.png",
        "bigFont-xuhd.png",
        "icons/player_01-xuhd.png"
    };

    auto ordered = buildOrderedSearchPaths(fu);
    for (auto const& sp : ordered) {
        for (char const* probe : kProbeAssets) {
            std::string full = joinRelativeToDir(sp.path, probe);
            std::error_code ec;
            if (std::filesystem::is_regular_file(toNativePath(full), ec) && !ec) {
                return true;
            }
        }
    }
    return false;
}

std::optional<std::filesystem::path> ExtraHighManager::findUnappliedTextureLoaderPack() const {
    auto* tlMod = Loader::get()->getLoadedMod("geode.texture-loader");
    if (!tlMod) return std::nullopt;

    auto configDir = tlMod->getConfigDir().toStdPath();
    if (!configDir) return std::nullopt;

    std::error_code ec;
    auto packDir = *configDir / "packs" / extra_high_internal::kPackFolderName;
    if (std::filesystem::is_directory(packDir, ec) && !ec) {
        static constexpr char const* kProbes[] = {
            "GJ_GameSheet-xuhd.png",
            "bigFont-xuhd.png",
            "icons/player_01-xuhd.png"
        };
        for (char const* p : kProbes) {
            if (std::filesystem::is_regular_file(packDir / p, ec) && !ec) {
                return packDir;
            }
        }
    }
    auto packZip = *configDir / "packs" / extra_high_internal::kPackAssetName;
    if (std::filesystem::is_regular_file(packZip, ec) && !ec) {
        return packZip;
    }
    return std::nullopt;
}

std::vector<ExtraHighManager::SearchCandidate> ExtraHighManager::buildOrderedSearchPaths(
    CCFileUtils* fu
) const {
    std::vector<SearchCandidate> ordered;
    if (!fu) return ordered;

    std::vector<std::string> extraPaths;
    std::string managedPath;
    {
        std::lock_guard lock(m_searchPathMutex);
        extraPaths = m_extraSearchPaths;
        managedPath = m_managedPackPath;
    }

    // Avoid duplicating the managed pack path if Texture Loader or an API caller already added it.
    if (!managedPath.empty()) {
        std::string const managedCmp = canonicalComparePath(managedPath);
        for (auto const& sp : fu->m_searchPathArray) {
            if (canonicalComparePath(sp) == managedCmp) {
                managedPath.clear();
                break;
            }
        }
        if (!managedPath.empty()) {
            for (auto const& ep : extraPaths) {
                if (canonicalComparePath(ep) == managedCmp) {
                    managedPath.clear();
                    break;
                }
            }
        }
    }

    ordered.reserve(fu->m_searchPathArray.size() + extraPaths.size() + (managedPath.empty() ? 0 : 1));

    bool const hasExtra = !extraPaths.empty() || !managedPath.empty();
    bool insertedExtra = !hasExtra;
    auto pushExtras = [&]() {
        for (auto const& ep : extraPaths) {
            ordered.push_back({ep, true});
        }
        if (!managedPath.empty()) {
            ordered.push_back({managedPath, true});
        }
    };

    for (auto const& sp : fu->m_searchPathArray) {
        if (!insertedExtra && isVanillaResourceSearchPath(sp, fu->m_strDefaultResRootPath)) {
            pushExtras();
            insertedExtra = true;
        }
        ordered.push_back({sp, false});
    }

    if (!insertedExtra) {
        pushExtras();
    }
    return ordered;
}

void ExtraHighManager::clearRuntimeCaches() {
    uint64_t newGen = m_reloadGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    // Prune stale async provenance entries from previous generations while preserving any
    // newly queued loads. Live CCTexture2D* and CCImage* entries are removed by their deleting
    // destructor hooks (and cleared on initWithData / initWithImageData reuse).
    {
        std::lock_guard lock(m_asyncProvMutex);
        for (auto it = m_asyncProvenance.begin(); it != m_asyncProvenance.end(); ) {
            if (it->second.generation < newGen) {
                it = m_asyncProvenance.erase(it);
            } else {
                ++it;
            }
        }
    }
    clearGpuFitCache();
}

bool ExtraHighManager::isImageExtension(std::string_view path) {
    return endsWithCaseInsensitive(path, ".png") ||
           endsWithCaseInsensitive(path, ".jpg") ||
           endsWithCaseInsensitive(path, ".jpeg") ||
           endsWithCaseInsensitive(path, ".webp");
}

bool ExtraHighManager::isPlistExtension(std::string_view path) {
    return endsWithCaseInsensitive(path, ".plist");
}

bool ExtraHighManager::isFntExtension(std::string_view path) {
    return endsWithCaseInsensitive(path, ".fnt");
}

bool ExtraHighManager::isSupportedAssetExtension(std::string_view path) {
    return isImageExtension(path) || isPlistExtension(path) || isFntExtension(path);
}

bool ExtraHighManager::isXuhdPath(std::string_view path) {
    size_t dot = findExtensionDot(path);
    std::string_view stem = (dot == std::string_view::npos) ? path : path.substr(0, dot);
    return endsWithCaseInsensitive(stem, "-xuhd");
}

bool ExtraHighManager::hasUhdSuffix(std::string_view path) {
    size_t dot = findExtensionDot(path);
    std::string_view stem = (dot == std::string_view::npos) ? path : path.substr(0, dot);
    return endsWithCaseInsensitive(stem, "-uhd") && !endsWithCaseInsensitive(stem, "-xuhd");
}

bool ExtraHighManager::hasHdSuffix(std::string_view path) {
    size_t dot = findExtensionDot(path);
    std::string_view stem = (dot == std::string_view::npos) ? path : path.substr(0, dot);
    return endsWithCaseInsensitive(stem, "-hd") &&
           !endsWithCaseInsensitive(stem, "-uhd") &&
           !endsWithCaseInsensitive(stem, "-xuhd");
}

std::string ExtraHighManager::stripQualitySuffix(std::string_view filename) {
    size_t dot = findExtensionDot(filename);
    if (dot == std::string_view::npos) return std::string(filename);

    std::string_view stem = filename.substr(0, dot);
    std::string_view ext = filename.substr(dot);

    if (endsWithCaseInsensitive(stem, "-xuhd")) {
        stem = stem.substr(0, stem.size() - 5);
    } else if (endsWithCaseInsensitive(stem, "-uhd")) {
        stem = stem.substr(0, stem.size() - 4);
    } else if (endsWithCaseInsensitive(stem, "-hd")) {
        stem = stem.substr(0, stem.size() - 3);
    }

    std::string res;
    res.reserve(stem.size() + ext.size());
    res.append(stem);
    res.append(ext);
    return res;
}

std::string ExtraHighManager::makeXuhdFilename(std::string_view filename) {
    size_t dot = findExtensionDot(filename);
    if (dot == std::string_view::npos) return {};

    std::string_view stem = filename.substr(0, dot);
    std::string_view ext = filename.substr(dot);

    if (endsWithCaseInsensitive(stem, "-xuhd")) {
        return std::string(filename);
    }
    if (endsWithCaseInsensitive(stem, "-uhd")) {
        std::string res;
        res.reserve(filename.size() + 1);
        res.append(stem.substr(0, stem.size() - 4));
        res.append("-xuhd");
        res.append(ext);
        return res;
    }
    if (endsWithCaseInsensitive(stem, "-hd")) {
        return {};
    }

    std::string res;
    res.reserve(filename.size() + 5);
    res.append(stem);
    res.append("-xuhd");
    res.append(ext);
    return res;
}

std::string ExtraHighManager::makeUhdFilename(std::string_view filename) {
    size_t dot = findExtensionDot(filename);
    if (dot == std::string_view::npos) return {};

    std::string_view stem = filename.substr(0, dot);
    std::string_view ext = filename.substr(dot);

    if (endsWithCaseInsensitive(stem, "-xuhd")) {
        std::string res;
        res.reserve(filename.size());
        res.append(stem.substr(0, stem.size() - 5));
        res.append("-uhd");
        res.append(ext);
        return res;
    }
    if (endsWithCaseInsensitive(stem, "-uhd")) {
        return std::string(filename);
    }
    if (endsWithCaseInsensitive(stem, "-hd")) {
        return {};
    }

    std::string res;
    res.reserve(filename.size() + 4);
    res.append(stem);
    res.append("-uhd");
    res.append(ext);
    return res;
}

std::string ExtraHighManager::makeHdFilename(std::string_view filename) {
    size_t dot = findExtensionDot(filename);
    if (dot == std::string_view::npos) return {};

    std::string_view stem = filename.substr(0, dot);
    std::string_view ext = filename.substr(dot);

    if (endsWithCaseInsensitive(stem, "-xuhd")) {
        stem = stem.substr(0, stem.size() - 5);
    } else if (endsWithCaseInsensitive(stem, "-uhd")) {
        stem = stem.substr(0, stem.size() - 4);
    } else if (endsWithCaseInsensitive(stem, "-hd")) {
        return std::string(filename);
    }

    std::string res;
    res.reserve(stem.size() + 3 + ext.size());
    res.append(stem);
    res.append("-hd");
    res.append(ext);
    return res;
}

std::string ExtraHighManager::stripXuhdToUhd(std::string_view filename) {
    size_t dot = findExtensionDot(filename);
    if (dot == std::string_view::npos) return std::string(filename);

    std::string_view stem = filename.substr(0, dot);
    std::string_view ext = filename.substr(dot);
    if (endsWithCaseInsensitive(stem, "-xuhd")) {
        std::string res;
        res.reserve(filename.size());
        res.append(stem.substr(0, stem.size() - 5));
        res.append("-uhd");
        res.append(ext);
        return res;
    }
    return std::string(filename);
}

std::string ExtraHighManager::replaceExtension(std::string_view path, std::string_view newExt) {
    size_t dot = findExtensionDot(path);
    if (dot == std::string_view::npos) {
        std::string res(path);
        res.append(newExt);
        return res;
    }
    std::string res;
    res.reserve(dot + newExt.size());
    res.append(path.substr(0, dot));
    res.append(newExt);
    return res;
}

std::string_view ExtraHighManager::filenamePart(std::string_view path) {
    size_t slash = path.find_last_of("/\\");
    if (slash == std::string_view::npos) return path;
    return path.substr(slash + 1);
}

std::string ExtraHighManager::directoryPart(std::string_view path) {
    size_t slash = path.find_last_of("/\\");
    if (slash == std::string_view::npos) return {};
    return std::string(path.substr(0, slash + 1));
}

std::string ExtraHighManager::joinRelativeToDir(std::string_view dir, std::string_view rel) {
    if (rel.empty()) return std::string(dir);
    if (dir.empty()) return std::string(rel);
    if (rel[0] == '/' || rel[0] == '\\' || (rel.size() >= 2 && rel[1] == ':')) {
        return std::string(rel);
    }
    std::string res(dir);
    if (res.back() != '/' && res.back() != '\\') {
        res.push_back('/');
    }
    res.append(rel);
    return res;
}

bool ExtraHighManager::isVanillaResourceSearchPath(
    std::string_view searchPath,
    std::string_view defaultRoot
) {
    if (searchPath.empty()) return true;
    std::string norm = canonicalComparePath(searchPath);
    if (norm == "resources") {
        return true;
    }
    if (!defaultRoot.empty()) {
        std::string normDefault = canonicalComparePath(defaultRoot);
        if (!normDefault.empty() && norm == normDefault) {
            return true;
        }
    }
    auto const& vanillaRes = getVanillaResourcesCanonicalPath();
    if (!vanillaRes.empty() && norm == vanillaRes) {
        return true;
    }
    return false;
}

std::filesystem::path ExtraHighManager::toNativePath(std::string_view path) {
    if (path.empty()) return {};
#ifdef GEODE_IS_WINDOWS
    auto convert = [](UINT cp, DWORD flags, std::string_view s) -> std::wstring {
        if (s.empty() || s.size() > static_cast<size_t>(INT_MAX)) return {};
        int len = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (len <= 0) return {};
        std::wstring wide(static_cast<size_t>(len), L'\0');
        int written = MultiByteToWideChar(
            cp, flags, s.data(), static_cast<int>(s.size()), wide.data(), len
        );
        if (written <= 0) return {};
        return wide;
    };

    // Try strict UTF-8 first (Geode / API paths), falling back to Windows ANSI code page
    // (CP_ACP) for narrow paths returned by CCFileUtilsWin32::getPathForFilename.
    if (std::wstring wide = convert(CP_UTF8, MB_ERR_INVALID_CHARS, path); !wide.empty()) {
        return std::filesystem::path(std::move(wide));
    }
    if (std::wstring wide = convert(CP_ACP, 0, path); !wide.empty()) {
        return std::filesystem::path(std::move(wide));
    }
    return {};
#else
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<char8_t const*>(path.data()), path.size())
    );
#endif
}

std::string ExtraHighManager::normalizeSearchPath(std::filesystem::path const& path) {
    auto u8 = path.generic_u8string();
    std::string s(reinterpret_cast<char const*>(u8.data()), u8.size());
    if (!s.empty() && s.back() != '/') {
        s.push_back('/');
    }
    return s;
}

ExtraHighManager::PlistTexMetaResult ExtraHighManager::extractPlistTextureFileName(
    std::string const& plistPath
) {
    std::filesystem::path native = toNativePath(plistPath);
    if (native.empty()) return {PlistTexMetaStatus::ParseError, {}};

    std::ifstream file(native, std::ios::binary);
    if (!file.is_open()) return {PlistTexMetaStatus::ParseError, {}};

    file.seekg(0, std::ios::end);
    auto fileSize = file.tellg();
    if (fileSize <= 0 || fileSize > 64 * 1024 * 1024) {
        return {PlistTexMetaStatus::ParseError, {}};
    }

    std::string content(static_cast<size_t>(fileSize), '\0');
    file.seekg(0, std::ios::beg);
    if (!file.read(content.data(), fileSize)) {
        return {PlistTexMetaStatus::ParseError, {}};
    }

    auto result = parsePlistMetadataTexture(content);
    auto const contents = trimTrailingNuls(content);
    result.contentSize = contents.size();
    result.contentHash = std::hash<std::string_view>{}(contents);
    return result;
}

std::string ExtraHighManager::extractFntPageFileName(std::string const& fntPath) {
    std::filesystem::path native = toNativePath(fntPath);
    if (native.empty()) return {};

    std::ifstream file(native, std::ios::binary);
    if (!file.is_open()) return {};

    std::string line;
    int linesRead = 0;
    while (linesRead < 16 && std::getline(file, line)) {
        ++linesRead;
        if (line.rfind("page ", 0) == 0 || line.find(" page ") != std::string::npos) {
            size_t fileKey = line.find("file=");
            if (fileKey == std::string::npos) continue;
            size_t q1 = line.find('"', fileKey + 5);
            if (q1 == std::string::npos) continue;
            size_t q2 = line.find('"', q1 + 1);
            if (q2 == std::string::npos || q2 <= q1 + 1) continue;
            return line.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return {};
}

bool ExtraHighManager::probeImageDimensions(
    std::string const& fullPath,
    uint32_t& outWidth,
    uint32_t& outHeight
) {
    outWidth = 0;
    outHeight = 0;

    std::filesystem::path native = toNativePath(fullPath);
    if (native.empty()) return false;

    std::ifstream file(native, std::ios::binary);
    if (!file.is_open()) return false;

    if (endsWithCaseInsensitive(fullPath, ".png")) {
        return probePngDimensions(file, outWidth, outHeight);
    }
    if (endsWithCaseInsensitive(fullPath, ".jpg") || endsWithCaseInsensitive(fullPath, ".jpeg")) {
        return probeJpegDimensions(file, outWidth, outHeight);
    }
    if (endsWithCaseInsensitive(fullPath, ".webp")) {
        return probeWebpDimensions(file, outWidth, outHeight);
    }

    if (probePngDimensions(file, outWidth, outHeight)) return true;
    file.clear();
    if (probeWebpDimensions(file, outWidth, outHeight)) return true;
    file.clear();
    return probeJpegDimensions(file, outWidth, outHeight);
}
