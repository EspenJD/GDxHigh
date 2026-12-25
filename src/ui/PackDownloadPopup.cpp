#include "PackDownloadPopup.hpp"
#include "ExtraHighManager.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/Dirs.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/web.hpp>
#include <asp/fs/std.hpp>
#include <matjson.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef GEODE_IS_WINDOWS
    #include <Windows.h>
    #include <winhttp.h>
    #include <bcrypt.h>
#endif

// Optional event export bridge for geode.texture-loader::openPopup (no hard dependency required).
#pragma push_macro("MY_MOD_ID")
#ifdef MY_MOD_ID
    #undef MY_MOD_ID
#endif
#define MY_MOD_ID "geode.texture-loader"
#include <Geode/loader/EventExport.hpp>
namespace texture_loader_bridge {
    GEODE_EVENT_EXPORT(void, openPopup, (), ());
}
#pragma pop_macro("MY_MOD_ID")

using namespace geode::prelude;

namespace {
    enum class DownloadPhase : int {
        Idle = 0,
        CheckingRelease,
        Downloading,
        Verifying,
        Extracting,
        Succeeded,
        Cancelled,
        Failed
    };

    std::mutex g_activeDownloadMutex;
    std::weak_ptr<void> g_activeDownloadCancelToken;
    std::function<void()> g_activeDownloadAbortFn;
    std::atomic<bool> g_popupOpen{false};
    std::atomic<uint64_t> g_downloadAttemptSeq{0};

    std::string toLowerCopy(std::string_view sv) {
        std::string out;
        out.reserve(sv.size());
        for (unsigned char c : sv) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        return out;
    }

    std::string formatBytes(uint64_t bytes) {
        double val = static_cast<double>(bytes);
        if (bytes >= 1024ull * 1024ull * 1024ull) {
            return fmt::format("{:.2f} GB", val / (1024.0 * 1024.0 * 1024.0));
        }
        if (bytes >= 1024ull * 1024ull) {
            return fmt::format("{:.1f} MB", val / (1024.0 * 1024.0));
        }
        if (bytes >= 1024ull) {
            return fmt::format("{:.0f} KB", val / 1024.0);
        }
        return fmt::format("{} B", bytes);
    }

    std::string formatEta(double seconds) {
        if (!std::isfinite(seconds) || seconds < 0.0 || seconds > 86400.0) {
            return "--:--";
        }
        int totalSec = static_cast<int>(seconds + 0.5);
        int mins = totalSec / 60;
        int secs = totalSec % 60;
        if (mins >= 60) {
            int hrs = mins / 60;
            mins %= 60;
            return fmt::format("{}:{:02d}:{:02d}", hrs, mins, secs);
        }
        return fmt::format("{}:{:02d}", mins, secs);
    }

    std::string extractSha256Hex(std::string_view text) {
        size_t i = 0;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        std::string hex;
        hex.reserve(64);
        while (i < text.size() && hex.size() < 64 &&
               std::isxdigit(static_cast<unsigned char>(text[i]))) {
            hex.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
            ++i;
        }
        return (hex.size() == 64) ? hex : std::string{};
    }

    std::filesystem::path choosePackInstallDir() {
        // Prefer Texture Loader's packs folder when installed so the pack also appears in
        // Texture Loader's UI and can be reordered or toggled alongside other packs.
        if (auto* tlMod = Loader::get()->getLoadedMod("geode.texture-loader")) {
            if (auto tlCfg = tlMod->getConfigDir().toStdPath()) {
                return *tlCfg / "packs" / extra_high_internal::kPackFolderName;
            }
        }
        if (auto saveDir = Mod::get()->getSaveDir().toStdPath()) {
            return *saveDir / "packs" / extra_high_internal::kPackFolderName;
        }
        return std::filesystem::current_path() / "geode" / "config" /
               "snix.extra_high_quality" / "packs" / extra_high_internal::kPackFolderName;
    }

    asp::fs::Path toAspPath(std::filesystem::path const& p) {
        auto u8 = p.u8string();
        return asp::fs::Path(std::string(reinterpret_cast<char const*>(u8.data()), u8.size()));
    }

    bool isSafeRelativeZipEntry(std::filesystem::path const& rel, std::filesystem::path& outClean) {
        if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
            return false;
        }
        std::filesystem::path cleaned;
        for (auto const& part : rel) {
            auto s = part.u8string();
            if (s.empty() || s == u8".") continue;
            if (s == u8"..") return false;
            cleaned /= part;
        }
        if (cleaned.empty()) return false;
        outClean = std::move(cleaned);
        return true;
    }

    bool directoryContainsAnyXuhdAsset(std::filesystem::path const& dir) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec) || ec) return false;
        for (auto const& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec) || ec) continue;
            auto name = toLowerCopy(entry.path().filename().string());
            if (name.find("-xuhd.") != std::string::npos) {
                return true;
            }
        }
        return false;
    }

#ifdef GEODE_IS_WINDOWS
    std::wstring utf8ToWide(std::string_view utf8) {
        if (utf8.empty()) return {};
        int needed = MultiByteToWideChar(
            CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0
        );
        if (needed <= 0) return {};
        std::wstring out(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(
            CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed
        );
        return out;
    }

    struct ParsedUrl {
        std::wstring host;
        std::wstring pathAndQuery;
        INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        bool isHttps = true;
    };

    bool crackUrl(std::string_view url, ParsedUrl& out) {
        std::wstring wide = utf8ToWide(url);
        if (wide.empty()) return false;

        URL_COMPONENTS comps{};
        comps.dwStructSize = sizeof(comps);
        comps.dwHostNameLength = static_cast<DWORD>(-1);
        comps.dwUrlPathLength = static_cast<DWORD>(-1);
        comps.dwExtraInfoLength = static_cast<DWORD>(-1);

        if (!WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &comps)) {
            return false;
        }
        if (comps.nScheme != INTERNET_SCHEME_HTTPS && comps.nScheme != INTERNET_SCHEME_HTTP) {
            return false;
        }
        out.isHttps = (comps.nScheme == INTERNET_SCHEME_HTTPS);
        out.port = comps.nPort;
        out.host.assign(comps.lpszHostName, comps.dwHostNameLength);
        out.pathAndQuery.assign(comps.lpszUrlPath, comps.dwUrlPathLength);
        if (comps.dwExtraInfoLength > 0 && comps.lpszExtraInfo) {
            out.pathAndQuery.append(comps.lpszExtraInfo, comps.dwExtraInfoLength);
        }
        if (out.pathAndQuery.empty()) {
            out.pathAndQuery = L"/";
        }
        return !out.host.empty();
    }

    HINTERNET openWinHttpSession() {
        HINTERNET session = WinHttpOpen(
            L"ExtraHighQuality-GeodeMod/1.0",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0
        );
        if (!session) {
            session = WinHttpOpen(
                L"ExtraHighQuality-GeodeMod/1.0",
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0
            );
        }
        if (session) {
            WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
        }
        return session;
    }

    class Sha256Hasher {
    public:
        bool init() {
            if (BCryptOpenAlgorithmProvider(&m_alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
                return false;
            }
            DWORD objLen = 0;
            DWORD cbData = 0;
            if (BCryptGetProperty(
                    m_alg, BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0
                ) != 0 || objLen == 0) {
                return false;
            }
            m_hashObj.resize(objLen);
            if (BCryptCreateHash(
                    m_alg, &m_hash, m_hashObj.data(),
                    static_cast<ULONG>(m_hashObj.size()), nullptr, 0, 0
                ) != 0) {
                return false;
            }
            return true;
        }

        bool update(void const* data, size_t size) {
            if (!m_hash || size == 0) return m_hash != nullptr;
            return BCryptHashData(
                m_hash,
                const_cast<PUCHAR>(static_cast<UCHAR const*>(data)),
                static_cast<ULONG>(size),
                0
            ) == 0;
        }

        std::string finishHex() {
            if (!m_hash) return {};
            std::array<UCHAR, 32> digest{};
            if (BCryptFinishHash(m_hash, digest.data(), static_cast<ULONG>(digest.size()), 0) != 0) {
                return {};
            }
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(64);
            for (UCHAR b : digest) {
                out.push_back(kHex[(b >> 4) & 0xF]);
                out.push_back(kHex[b & 0xF]);
            }
            return out;
        }

        ~Sha256Hasher() {
            if (m_hash) BCryptDestroyHash(m_hash);
            if (m_alg) BCryptCloseAlgorithmProvider(m_alg, 0);
        }

    private:
        BCRYPT_ALG_HANDLE m_alg = nullptr;
        BCRYPT_HASH_HANDLE m_hash = nullptr;
        std::vector<UCHAR> m_hashObj;
    };
#endif
}

struct PackDownloadPopup::DownloadState {
    std::atomic<int> phase{static_cast<int>(DownloadPhase::Idle)};
    std::atomic<bool> cancelled{false};
    std::atomic<uint64_t> downloadedBytes{0};
    std::atomic<uint64_t> totalBytes{0};
    std::atomic<double> bytesPerSecond{0.0};
    std::atomic<uint32_t> extractedFiles{0};
    std::atomic<uint32_t> totalFiles{0};

    std::mutex textMutex;
    std::string statusText;
    std::string errorMessage;
    std::filesystem::path installedDir;

#ifdef GEODE_IS_WINDOWS
    std::mutex handleMutex;
    HINTERNET activeRequest = nullptr;
    HINTERNET activeConnect = nullptr;
    HINTERNET activeSession = nullptr;
#endif

    void setStatus(std::string s) {
        std::lock_guard lock(textMutex);
        statusText = std::move(s);
    }

    std::string getStatus() {
        std::lock_guard lock(textMutex);
        return statusText;
    }

    void setError(std::string err) {
        {
            std::lock_guard lock(textMutex);
            errorMessage = std::move(err);
        }
        phase.store(static_cast<int>(DownloadPhase::Failed), std::memory_order_release);
    }

    std::string getError() {
        std::lock_guard lock(textMutex);
        return errorMessage;
    }

    void abortNetwork() {
        cancelled.store(true, std::memory_order_release);
#ifdef GEODE_IS_WINDOWS
        std::lock_guard lock(handleMutex);
        if (activeRequest) {
            WinHttpCloseHandle(activeRequest);
            activeRequest = nullptr;
        }
        if (activeConnect) {
            WinHttpCloseHandle(activeConnect);
            activeConnect = nullptr;
        }
        if (activeSession) {
            WinHttpCloseHandle(activeSession);
            activeSession = nullptr;
        }
#endif
    }
};

namespace {
#ifdef GEODE_IS_WINDOWS
    struct ActiveHandlesGuard {
        std::shared_ptr<PackDownloadPopup::DownloadState> state;
        HINTERNET session = nullptr;
        HINTERNET connect = nullptr;
        HINTERNET request = nullptr;

        void attach(HINTERNET s, HINTERNET c, HINTERNET r) {
            std::lock_guard lock(state->handleMutex);
            session = s;
            connect = c;
            request = r;
            state->activeSession = s;
            state->activeConnect = c;
            state->activeRequest = r;
        }

        ~ActiveHandlesGuard() {
            std::lock_guard lock(state->handleMutex);
            if (state->activeRequest == request && request) {
                WinHttpCloseHandle(request);
                state->activeRequest = nullptr;
            }
            if (state->activeConnect == connect && connect) {
                WinHttpCloseHandle(connect);
                state->activeConnect = nullptr;
            }
            if (state->activeSession == session && session) {
                WinHttpCloseHandle(session);
                state->activeSession = nullptr;
            }
        }
    };

    bool winHttpFetchSmallText(
        std::shared_ptr<PackDownloadPopup::DownloadState> const& state,
        std::string_view url,
        wchar_t const* extraHeaders,
        size_t maxBytes,
        DWORD& outStatusCode,
        std::string& outBody,
        std::string& outErr
    ) {
        outStatusCode = 0;
        outBody.clear();
        if (state->cancelled.load(std::memory_order_acquire)) {
            outErr = "Cancelled";
            return false;
        }

        ParsedUrl parsed;
        if (!crackUrl(url, parsed)) {
            outErr = "Invalid download URL.";
            return false;
        }

        HINTERNET session = openWinHttpSession();
        if (!session) {
            outErr = fmt::format("WinHTTP init failed (error {}).", GetLastError());
            return false;
        }
        HINTERNET connect = WinHttpConnect(session, parsed.host.c_str(), parsed.port, 0);
        if (!connect) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(session);
            outErr = fmt::format("Failed to connect (error {}).", err);
            return false;
        }
        DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET request = WinHttpOpenRequest(
            connect, L"GET", parsed.pathAndQuery.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags
        );
        if (!request) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            outErr = fmt::format("Failed to open HTTP request (error {}).", err);
            return false;
        }

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

        ActiveHandlesGuard guard{state};
        guard.attach(session, connect, request);

        if (state->cancelled.load(std::memory_order_acquire)) {
            outErr = "Cancelled";
            return false;
        }

        BOOL ok = WinHttpSendRequest(
            request,
            extraHeaders ? extraHeaders : WINHTTP_NO_ADDITIONAL_HEADERS,
            extraHeaders ? static_cast<DWORD>(-1L) : 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0
        );
        if (!ok || !WinHttpReceiveResponse(request, nullptr)) {
            if (state->cancelled.load(std::memory_order_acquire)) {
                outErr = "Cancelled";
            } else {
                outErr = fmt::format("Network request failed (error {}).", GetLastError());
            }
            return false;
        }

        DWORD statusSize = sizeof(outStatusCode);
        WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &outStatusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX
        );

        std::array<char, 8192> buf{};
        for (;;) {
            if (state->cancelled.load(std::memory_order_acquire)) {
                outErr = "Cancelled";
                return false;
            }
            DWORD bytesRead = 0;
            if (!WinHttpReadData(request, buf.data(), static_cast<DWORD>(buf.size()), &bytesRead)) {
                if (state->cancelled.load(std::memory_order_acquire)) {
                    outErr = "Cancelled";
                } else {
                    outErr = fmt::format("Network read failed (error {}).", GetLastError());
                }
                return false;
            }
            if (bytesRead == 0) break;
            if (outBody.size() + bytesRead > maxBytes) {
                outErr = "Response exceeded expected size limit.";
                return false;
            }
            outBody.append(buf.data(), bytesRead);
        }
        return true;
    }

    bool winHttpStreamToFile(
        std::shared_ptr<PackDownloadPopup::DownloadState> const& state,
        std::string_view url,
        std::filesystem::path const& destFile,
        uint64_t fallbackExpectedSize,
        DWORD& outStatusCode,
        std::string& outSha256Hex,
        std::string& outErr
    ) {
        outStatusCode = 0;
        outSha256Hex.clear();

        ParsedUrl parsed;
        if (!crackUrl(url, parsed)) {
            outErr = "Invalid pack download URL.";
            return false;
        }

        HINTERNET session = openWinHttpSession();
        if (!session) {
            outErr = fmt::format("WinHTTP init failed (error {}).", GetLastError());
            return false;
        }
        HINTERNET connect = WinHttpConnect(session, parsed.host.c_str(), parsed.port, 0);
        if (!connect) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(session);
            outErr = fmt::format("Failed to connect to GitHub (error {}).", err);
            return false;
        }
        DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET request = WinHttpOpenRequest(
            connect, L"GET", parsed.pathAndQuery.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags
        );
        if (!request) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            outErr = fmt::format("Failed to open download request (error {}).", err);
            return false;
        }

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

        ActiveHandlesGuard guard{state};
        guard.attach(session, connect, request);

        if (state->cancelled.load(std::memory_order_acquire)) {
            outErr = "Cancelled";
            return false;
        }

        BOOL ok = WinHttpSendRequest(
            request,
            WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0
        );
        if (!ok || !WinHttpReceiveResponse(request, nullptr)) {
            if (state->cancelled.load(std::memory_order_acquire)) {
                outErr = "Cancelled";
            } else {
                outErr = fmt::format("Failed to reach GitHub Releases (error {}).", GetLastError());
            }
            return false;
        }

        DWORD statusSize = sizeof(outStatusCode);
        WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &outStatusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX
        );

        if (outStatusCode != 200) {
            if (outStatusCode == 404) {
                outErr = "No 8x pack release found on GitHub yet (HTTP 404).";
            } else {
                outErr = fmt::format("GitHub returned HTTP {} while downloading the pack.", outStatusCode);
            }
            return false;
        }

        uint64_t contentLength = fallbackExpectedSize;
        wchar_t lenBuf[64]{};
        DWORD lenBytes = sizeof(lenBuf);
        if (WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_CONTENT_LENGTH,
                WINHTTP_HEADER_NAME_BY_INDEX,
                lenBuf,
                &lenBytes,
                WINHTTP_NO_HEADER_INDEX
            )) {
            try {
                uint64_t parsedLen = std::stoull(lenBuf);
                if (parsedLen > 0) contentLength = parsedLen;
            } catch (...) {}
        }

        state->downloadedBytes.store(0, std::memory_order_release);
        state->totalBytes.store(contentLength, std::memory_order_release);
        state->bytesPerSecond.store(0.0, std::memory_order_release);

        std::error_code ec;
        std::filesystem::create_directories(destFile.parent_path(), ec);
        std::ofstream out(destFile, std::ios::binary | std::ios::trunc);
        if (!out) {
            outErr = "Could not create temporary download file (check disk space/permissions).";
            return false;
        }

        Sha256Hasher hasher;
        bool const hashingOk = hasher.init();

        std::vector<uint8_t> chunk(64 * 1024);
        uint64_t totalRead = 0;
        uint64_t windowRead = 0;
        auto windowStart = std::chrono::steady_clock::now();
        double emaBps = 0.0;

        for (;;) {
            if (state->cancelled.load(std::memory_order_acquire)) {
                out.close();
                outErr = "Cancelled";
                return false;
            }

            DWORD bytesRead = 0;
            if (!WinHttpReadData(
                    request, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead
                )) {
                out.close();
                if (state->cancelled.load(std::memory_order_acquire)) {
                    outErr = "Cancelled";
                } else {
                    outErr = fmt::format("Download interrupted (error {}).", GetLastError());
                }
                return false;
            }
            if (bytesRead == 0) break;

            out.write(reinterpret_cast<char const*>(chunk.data()), bytesRead);
            if (!out) {
                out.close();
                outErr = "Disk write failed while downloading (check available free space).";
                return false;
            }
            if (hashingOk) {
                (void)hasher.update(chunk.data(), bytesRead);
            }

            totalRead += bytesRead;
            windowRead += bytesRead;
            state->downloadedBytes.store(totalRead, std::memory_order_release);

            auto now = std::chrono::steady_clock::now();
            double elapsed = std::chrono::duration<double>(now - windowStart).count();
            if (elapsed >= 0.25) {
                double instBps = static_cast<double>(windowRead) / elapsed;
                emaBps = (emaBps <= 0.0) ? instBps : (emaBps * 0.7 + instBps * 0.3);
                state->bytesPerSecond.store(emaBps, std::memory_order_release);
                windowRead = 0;
                windowStart = now;
            }
        }

        out.flush();
        if (!out) {
            out.close();
            outErr = "Failed to flush downloaded archive to disk.";
            return false;
        }
        out.close();

        if (contentLength > 0 && totalRead != contentLength) {
            outErr = fmt::format(
                "Incomplete download ({} of {}). Please retry.",
                formatBytes(totalRead), formatBytes(contentLength)
            );
            return false;
        }

        if (hashingOk) {
            outSha256Hex = hasher.finishHex();
        }
        return true;
    }
#endif

    void runPackDownloadWorker(
        std::shared_ptr<PackDownloadPopup::DownloadState> state,
        std::filesystem::path targetDir
    ) {
        auto cleanupTemp = [](std::filesystem::path const& p) {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        };

#ifndef GEODE_IS_WINDOWS
        state->setError("Automatic pack download is only supported on Windows.");
        return;
#else
        state->phase.store(static_cast<int>(DownloadPhase::CheckingRelease), std::memory_order_release);
        state->setStatus("Checking GitHub Releases...");

        std::string downloadUrl = extra_high_internal::kGitHubDirectPackUrl;
        std::string shaUrl = extra_high_internal::kGitHubDirectSha256Url;
        std::string releaseTag;
        uint64_t expectedSize = 0;

        {
            DWORD apiStatus = 0;
            std::string apiBody;
            std::string apiErr;
            bool fetched = winHttpFetchSmallText(
                state,
                extra_high_internal::kGitHubLatestReleaseApiUrl,
                L"Accept: application/vnd.github+json\r\n",
                2 * 1024 * 1024,
                apiStatus,
                apiBody,
                apiErr
            );
            if (state->cancelled.load(std::memory_order_acquire)) {
                state->phase.store(static_cast<int>(DownloadPhase::Cancelled), std::memory_order_release);
                return;
            }

            if (fetched && apiStatus == 200) {
                if (auto parsed = matjson::parse(apiBody)) {
                    auto const& root = parsed.unwrap();
                    releaseTag = root["tag_name"].asString().unwrapOr("");
                    if (root["assets"].isArray()) {
                        std::string fallbackZipUrl;
                        uint64_t fallbackZipSize = 0;
                        bool foundExactZip = false;
                        bool foundSha = false;

                        for (auto const& asset : root["assets"].asArray().unwrap()) {
                            auto name = asset["name"].asString().unwrapOr("");
                            auto url = asset["browser_download_url"].asString().unwrapOr("");
                            uint64_t sz = asset["size"].asUInt().unwrapOr(0);
                            if (name.empty() || url.empty()) continue;

                            auto low = toLowerCopy(name);
                            if (low == toLowerCopy(extra_high_internal::kPackAssetName)) {
                                downloadUrl = url;
                                expectedSize = sz;
                                foundExactZip = true;
                            } else if (low == toLowerCopy(extra_high_internal::kPackSha256AssetName)) {
                                shaUrl = url;
                                foundSha = true;
                            } else if (!foundExactZip && low.ends_with(".zip") &&
                                       (low.find("extra") != std::string::npos ||
                                        low.find("xuhd") != std::string::npos ||
                                        low.find("8x") != std::string::npos)) {
                                fallbackZipUrl = url;
                                fallbackZipSize = sz;
                            }
                        }

                        if (!foundExactZip && !fallbackZipUrl.empty()) {
                            downloadUrl = fallbackZipUrl;
                            expectedSize = fallbackZipSize;
                        }
                        if (!foundSha) {
                            shaUrl.clear();
                        }
                    }
                }
            } else if (fetched && apiStatus == 404) {
                state->setError(
                    "No Extra High (8x) pack release is published on GitHub yet.\n"
                    "Use 'Manual (GitHub)' to check releases or generate locally with tools/upscale_to_xuhd.py."
                );
                return;
            }
            // Any other API issue (e.g. GitHub API rate-limit 403) falls back cleanly to the direct URL.
        }

        // Fetch optional .sha256 sidecar checksum if published on the release.
        std::string expectedSha256;
        if (!shaUrl.empty() && !state->cancelled.load(std::memory_order_acquire)) {
            DWORD shaStatus = 0;
            std::string shaBody;
            std::string shaErr;
            if (winHttpFetchSmallText(state, shaUrl, nullptr, 4096, shaStatus, shaBody, shaErr) &&
                shaStatus == 200) {
                expectedSha256 = extractSha256Hex(shaBody);
            }
        }
        if (state->cancelled.load(std::memory_order_acquire)) {
            state->phase.store(static_cast<int>(DownloadPhase::Cancelled), std::memory_order_release);
            return;
        }

        uint64_t const attemptId = g_downloadAttemptSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        auto parentDir = targetDir.parent_path();
        auto partZip = parentDir / fmt::format("Vanilla-Extra-High-8x.{}.zip.part", attemptId);
        auto stagingDir = parentDir / fmt::format("{}.{}.staging", extra_high_internal::kPackFolderName, attemptId);
        auto oldDir = parentDir / fmt::format("{}.{}.old", extra_high_internal::kPackFolderName, attemptId);

        cleanupTemp(partZip);
        cleanupTemp(stagingDir);

        state->phase.store(static_cast<int>(DownloadPhase::Downloading), std::memory_order_release);
        if (!releaseTag.empty()) {
            state->setStatus(fmt::format("Downloading {} ({})...", extra_high_internal::kPackFolderName, releaseTag));
        } else {
            state->setStatus(fmt::format("Downloading {}...", extra_high_internal::kPackFolderName));
        }

        DWORD dlStatus = 0;
        std::string actualSha256;
        std::string dlErr;
        if (!winHttpStreamToFile(state, downloadUrl, partZip, expectedSize, dlStatus, actualSha256, dlErr)) {
            cleanupTemp(partZip);
            if (state->cancelled.load(std::memory_order_acquire)) {
                state->phase.store(static_cast<int>(DownloadPhase::Cancelled), std::memory_order_release);
            } else {
                state->setError(dlErr);
            }
            return;
        }

        if (!expectedSha256.empty()) {
            state->phase.store(static_cast<int>(DownloadPhase::Verifying), std::memory_order_release);
            state->setStatus("Verifying SHA-256 checksum...");
            if (actualSha256 != expectedSha256) {
                cleanupTemp(partZip);
                state->setError("Downloaded archive failed SHA-256 verification. Please retry.");
                return;
            }
        }

        state->phase.store(static_cast<int>(DownloadPhase::Extracting), std::memory_order_release);
        state->setStatus("Extracting 8x texture pack...");

        std::string extractErr;
        {
            auto unzipRes = geode::utils::file::Unzip::create(toAspPath(partZip));
            if (!unzipRes) {
                extractErr = fmt::format("Failed to open downloaded zip: {}", unzipRes.unwrapErr());
            } else {
                auto unzip = std::move(unzipRes).unwrap();
                auto entries = unzip.getEntries();

                // Detect a single top-level wrapper folder (e.g. "Vanilla Extra High (8x)/...")
                // so the extracted pack root always holds pack.json and -xuhd assets directly.
                std::filesystem::path commonRoot;
                bool hasCommonRoot = true;
                bool sawAnyEntry = false;
                for (auto const& e : entries) {
                    auto stdRel = e.toStdPath();
                    if (!stdRel) continue;
                    std::filesystem::path clean;
                    if (!isSafeRelativeZipEntry(*stdRel, clean)) {
                        hasCommonRoot = false;
                        break;
                    }
                    auto it = clean.begin();
                    if (it == clean.end()) continue;
                    auto first = *it;
                    auto next = std::next(it);
                    if (next == clean.end()) {
                        // A top-level file like pack.json means there is no wrapper directory.
                        std::string raw = e.string();
                        if (raw.empty() || (raw.back() != '/' && raw.back() != '\\')) {
                            hasCommonRoot = false;
                            break;
                        }
                    }
                    if (!sawAnyEntry) {
                        commonRoot = first;
                        sawAnyEntry = true;
                    } else if (first != commonRoot) {
                        hasCommonRoot = false;
                        break;
                    }
                }
                if (!sawAnyEntry) hasCommonRoot = false;

                // Count extractable file entries for smooth progress display.
                std::vector<std::pair<asp::fs::Path, std::filesystem::path>> fileQueue;
                fileQueue.reserve(entries.size());
                for (auto const& e : entries) {
                    std::string raw = e.string();
                    if (!raw.empty() && (raw.back() == '/' || raw.back() == '\\')) {
                        continue;
                    }
                    auto stdRel = e.toStdPath();
                    if (!stdRel) {
                        extractErr = "Archive contains an invalid entry path.";
                        break;
                    }
                    std::filesystem::path clean;
                    if (!isSafeRelativeZipEntry(*stdRel, clean)) {
                        extractErr = "Archive rejected: unsafe path detected inside zip.";
                        break;
                    }
                    if (hasCommonRoot) {
                        std::filesystem::path stripped;
                        auto it = clean.begin();
                        if (it != clean.end()) ++it;
                        for (; it != clean.end(); ++it) stripped /= *it;
                        if (stripped.empty()) continue;
                        clean = std::move(stripped);
                    }
                    fileQueue.emplace_back(e, stagingDir / clean);
                }

                if (extractErr.empty()) {
                    state->totalFiles.store(
                        static_cast<uint32_t>(fileQueue.size()),
                        std::memory_order_release
                    );
                    state->extractedFiles.store(0, std::memory_order_release);

                    std::error_code ec;
                    std::filesystem::create_directories(stagingDir, ec);
                    if (ec) {
                        extractErr = fmt::format("Failed to create staging folder: {}", ec.message());
                    }

                    uint32_t count = 0;
                    for (auto const& [entry, outPath] : fileQueue) {
                        if (!extractErr.empty()) break;
                        if (state->cancelled.load(std::memory_order_acquire)) break;

                        std::filesystem::create_directories(outPath.parent_path(), ec);
                        if (ec) {
                            extractErr = fmt::format("Failed to create folder: {}", ec.message());
                            break;
                        }
                        auto res = unzip.extractTo(entry, toAspPath(outPath));
                        if (!res) {
                            extractErr = fmt::format(
                                "Failed to extract '{}': {}", entry.string(), res.unwrapErr()
                            );
                            break;
                        }
                        ++count;
                        state->extractedFiles.store(count, std::memory_order_release);
                    }
                }
            }
        }

        // Delete the temporary zip now that Unzip has released its file handle.
        cleanupTemp(partZip);

        if (state->cancelled.load(std::memory_order_acquire)) {
            cleanupTemp(stagingDir);
            state->phase.store(static_cast<int>(DownloadPhase::Cancelled), std::memory_order_release);
            return;
        }
        if (!extractErr.empty()) {
            cleanupTemp(stagingDir);
            state->setError(extractErr);
            return;
        }
        if (!directoryContainsAnyXuhdAsset(stagingDir)) {
            cleanupTemp(stagingDir);
            state->setError("Downloaded archive does not contain any -xuhd textures.");
            return;
        }

        // Atomic swap: stagingDir -> targetDir (preserving existing pack on rename error).
        std::error_code ec;
        cleanupTemp(oldDir);
        bool movedOld = false;
        if (std::filesystem::exists(targetDir, ec)) {
            std::filesystem::rename(targetDir, oldDir, ec);
            if (ec) {
                cleanupTemp(stagingDir);
                state->setError(fmt::format(
                    "Could not replace existing pack folder (close other apps using it): {}",
                    ec.message()
                ));
                return;
            }
            movedOld = true;
        }

        std::filesystem::rename(stagingDir, targetDir, ec);
        if (ec) {
            if (movedOld) {
                std::error_code restoreEc;
                std::filesystem::rename(oldDir, targetDir, restoreEc);
            }
            cleanupTemp(stagingDir);
            state->setError(fmt::format("Could not finalize pack folder: {}", ec.message()));
            return;
        }
        if (movedOld) {
            cleanupTemp(oldDir);
        }

        {
            std::lock_guard lock(state->textMutex);
            state->installedDir = targetDir;
        }
        state->setStatus("Pack installed! Reloading textures...");
        state->phase.store(static_cast<int>(DownloadPhase::Succeeded), std::memory_order_release);
#endif
    }
}

PackDownloadPopup* PackDownloadPopup::create(
    bool triggeredByMissingPack,
    geode::Function<void()> onSkipOrContinue
) {
    auto* ret = new PackDownloadPopup();
    if (ret && ret->init(triggeredByMissingPack, std::move(onSkipOrContinue))) {
        ret->autorelease();
        return ret;
    }
    CC_SAFE_DELETE(ret);
    return nullptr;
}

PackDownloadPopup::~PackDownloadPopup() {
    if (m_state) {
        m_state->abortNetwork();
    }
    g_popupOpen.store(false, std::memory_order_release);
}

bool PackDownloadPopup::init(
    bool triggeredByMissingPack,
    geode::Function<void()> onSkipOrContinue
) {
    if (!Popup::init(436.f, 272.f)) {
        return false;
    }

    m_triggeredByMissingPack = triggeredByMissingPack;
    m_onSkipOrContinue = std::move(onSkipOrContinue);
    m_hasUnappliedTlPack = ExtraHighManager::get().findUnappliedTextureLoaderPack().has_value();

    this->setTitle("Extra High (8x) Textures");

    buildPromptView();
    buildProgressView();
    showPromptView();

    return true;
}

void PackDownloadPopup::buildPromptView() {
    auto const size = m_mainLayer->getContentSize();
    m_promptContainer = CCNode::create();
    m_promptContainer->setContentSize(size);
    m_promptContainer->setPosition({0.f, 0.f});
    m_mainLayer->addChild(m_promptContainer);

    std::string bodyText;
    if (m_hasUnappliedTlPack && m_triggeredByMissingPack) {
        bodyText =
            "Vanilla Extra High (8x) was found in your Texture Loader packs folder, "
            "but it is not enabled yet.\n\n"
            "Enable it in Texture Loader, download/re-install automatically from GitHub, "
            "open GitHub Releases manually, or skip.";
    } else if (m_triggeredByMissingPack) {
        bodyText =
            "No Extra High (8x) texture pack is active. Without an 8x pack, "
            "Extra High will fall back to High (4x) textures.\n\n"
            "Download the Vanilla Extra High (8x) pack automatically from GitHub (~550-760 MB), "
            "download it manually from GitHub Releases, or skip.";
    } else {
        bool const hasPack = ExtraHighManager::get().hasAnyActiveXuhdPack();
        bodyText = hasPack
            ? "An Extra High (8x) texture pack is already active.\n\n"
              "You can re-download the latest Vanilla Extra High (8x) pack automatically "
              "from GitHub Releases (~550-760 MB), or open GitHub Releases manually."
            : "Download the Vanilla Extra High (8x) texture pack automatically from GitHub "
              "(~550-760 MB), or open GitHub Releases to download and install it manually.";
    }

    m_promptBody = CCLabelBMFont::create(
        bodyText.c_str(), "chatFont.fnt", size.width - 42.f, kCCTextAlignmentCenter
    );
    m_promptBody->setScale(0.72f);
    m_promptBody->setPosition({size.width / 2.f, size.height - 92.f});
    m_promptContainer->addChild(m_promptBody);

    m_errorLabel = CCLabelBMFont::create(
        "", "chatFont.fnt", size.width - 42.f, kCCTextAlignmentCenter
    );
    m_errorLabel->setScale(0.60f);
    m_errorLabel->setColor({255, 115, 115});
    m_errorLabel->setPosition({size.width / 2.f, 102.f});
    m_errorLabel->setVisible(false);
    m_promptContainer->addChild(m_errorLabel);

    auto* menu = CCMenu::create();
    menu->setPosition({0.f, 0.f});
    m_promptContainer->addChild(menu);

    // Primary row: Download Automatically
    auto* dlSpr = ButtonSprite::create(
        "Download Automatically", "goldFont.fnt", "GJ_button_01.png", 0.8f
    );
    dlSpr->setScale(0.84f);
    auto* dlBtn = CCMenuItemSpriteExtra::create(
        dlSpr, this, menu_selector(PackDownloadPopup::onDownloadAuto)
    );
    dlBtn->setPosition({size.width / 2.f, 62.f});
    menu->addChild(dlBtn);

    // Secondary row: [Texture Loader] | Manual (GitHub) | Skip/Close
    std::vector<CCMenuItem*> bottomRow;

    if (m_hasUnappliedTlPack && Loader::get()->isModLoaded("geode.texture-loader")) {
        auto* tlSpr = ButtonSprite::create(
            "Texture Loader", "goldFont.fnt", "GJ_button_04.png", 0.72f
        );
        tlSpr->setScale(0.72f);
        auto* tlBtn = CCMenuItemSpriteExtra::create(
            tlSpr, this, menu_selector(PackDownloadPopup::onOpenTextureLoader)
        );
        bottomRow.push_back(tlBtn);
    }

    auto* ghSpr = ButtonSprite::create(
        "Manual (GitHub)", "goldFont.fnt", "GJ_button_05.png", 0.72f
    );
    ghSpr->setScale(0.74f);
    auto* ghBtn = CCMenuItemSpriteExtra::create(
        ghSpr, this, menu_selector(PackDownloadPopup::onManualGitHub)
    );
    bottomRow.push_back(ghBtn);

    auto* skipSpr = ButtonSprite::create(
        m_triggeredByMissingPack ? "Skip" : "Close",
        "goldFont.fnt",
        "GJ_button_06.png",
        0.72f
    );
    skipSpr->setScale(0.74f);
    auto* skipBtn = CCMenuItemSpriteExtra::create(
        skipSpr, this, menu_selector(PackDownloadPopup::onSkip)
    );
    bottomRow.push_back(skipBtn);

    constexpr float gap = 10.f;
    float totalW = 0.f;
    for (auto* item : bottomRow) {
        totalW += item->getScaledContentWidth();
    }
    if (bottomRow.size() > 1) {
        totalW += gap * static_cast<float>(bottomRow.size() - 1);
    }
    float curX = (size.width - totalW) * 0.5f;
    for (auto* item : bottomRow) {
        float w = item->getScaledContentWidth();
        item->setPosition({curX + w * 0.5f, 26.f});
        menu->addChild(item);
        curX += w + gap;
    }
}

void PackDownloadPopup::buildProgressView() {
    auto const size = m_mainLayer->getContentSize();
    m_progressContainer = CCNode::create();
    m_progressContainer->setContentSize(size);
    m_progressContainer->setPosition({0.f, 0.f});
    m_progressContainer->setVisible(false);
    m_mainLayer->addChild(m_progressContainer);

    m_statusLabel = CCLabelBMFont::create(
        "Preparing download...", "chatFont.fnt", size.width - 48.f, kCCTextAlignmentCenter
    );
    m_statusLabel->setScale(0.84f);
    m_statusLabel->setPosition({size.width / 2.f, size.height - 84.f});
    m_progressContainer->addChild(m_statusLabel);

    constexpr float trackW = 340.f;
    constexpr float trackH = 22.f;
    m_progressTrackInnerWidth = trackW - 6.f;

    auto* track = CCScale9Sprite::create("square02b_001.png");
    track->setContentSize({trackW, trackH});
    track->setColor({18, 22, 32});
    track->setOpacity(220);
    track->setPosition({size.width / 2.f, size.height / 2.f - 4.f});
    m_progressContainer->addChild(track);

    m_progressFill = CCLayerColor::create({65, 220, 125, 255}, 0.f, trackH - 6.f);
    m_progressFill->setPosition({3.f, 3.f});
    track->addChild(m_progressFill);

    m_percentLabel = CCLabelBMFont::create("0%", "bigFont.fnt");
    m_percentLabel->setScale(0.38f);
    m_percentLabel->setPosition({trackW / 2.f, trackH / 2.f + 1.f});
    track->addChild(m_percentLabel, 2);

    m_statsLabel = CCLabelBMFont::create(
        "Connecting to GitHub...", "chatFont.fnt", size.width - 48.f, kCCTextAlignmentCenter
    );
    m_statsLabel->setScale(0.72f);
    m_statsLabel->setColor({205, 215, 232});
    m_statsLabel->setPosition({size.width / 2.f, size.height / 2.f - 32.f});
    m_progressContainer->addChild(m_statsLabel);

    auto* menu = CCMenu::create();
    menu->setPosition({0.f, 0.f});
    m_progressContainer->addChild(menu);

    auto* cancelSpr = ButtonSprite::create("Cancel", "goldFont.fnt", "GJ_button_06.png", 0.8f);
    cancelSpr->setScale(0.8f);
    auto* cancelBtn = CCMenuItemSpriteExtra::create(
        cancelSpr, this, menu_selector(PackDownloadPopup::onCancelDownload)
    );
    cancelBtn->setPosition({size.width / 2.f, 34.f});
    menu->addChild(cancelBtn);
}

void PackDownloadPopup::showPromptView(std::string const& errorBanner) {
    m_downloading = false;
    this->unschedule(schedule_selector(PackDownloadPopup::pollDownloadProgress));
    if (m_promptContainer) m_promptContainer->setVisible(true);
    if (m_progressContainer) m_progressContainer->setVisible(false);
    if (m_errorLabel) {
        if (errorBanner.empty()) {
            m_errorLabel->setVisible(false);
        } else {
            m_errorLabel->setString(errorBanner.c_str());
            m_errorLabel->setVisible(true);
        }
    }
}

void PackDownloadPopup::showProgressView() {
    m_downloading = true;
    if (m_promptContainer) m_promptContainer->setVisible(false);
    if (m_progressContainer) m_progressContainer->setVisible(true);
    if (m_progressFill) {
        m_progressFill->setContentSize({0.f, m_progressFill->getContentSize().height});
    }
    if (m_percentLabel) m_percentLabel->setString("0%");
    if (m_statusLabel) m_statusLabel->setString("Checking GitHub Releases...");
    if (m_statsLabel) m_statsLabel->setString("Connecting...");
    this->schedule(schedule_selector(PackDownloadPopup::pollDownloadProgress), 0.1f);
}

void PackDownloadPopup::onDownloadAuto(CCObject*) {
    if (m_downloading) return;

    m_state = std::make_shared<DownloadState>();
    auto stateCopy = m_state;
    auto targetDir = choosePackInstallDir();

    {
        std::lock_guard lock(g_activeDownloadMutex);
        g_activeDownloadCancelToken = stateCopy;
        g_activeDownloadAbortFn = [weak = std::weak_ptr<DownloadState>(stateCopy)]() {
            if (auto s = weak.lock()) {
                s->abortNetwork();
            }
        };
    }

    showProgressView();

    std::thread([state = std::move(stateCopy), dir = std::move(targetDir)]() mutable {
        runPackDownloadWorker(state, std::move(dir));
    }).detach();
}

void PackDownloadPopup::onManualGitHub(CCObject*) {
    geode::utils::web::openLinkInBrowser(extra_high_internal::kGitHubReleasesPageUrl);
    if (auto* notif = Notification::create(
            "Opened GitHub Releases. Drop Vanilla-Extra-High-8x.zip into Texture Loader's packs folder.",
            NotificationIcon::Info,
            NOTIFICATION_LONG_TIME
        )) {
        notif->show();
    }
}

void PackDownloadPopup::onOpenTextureLoader(CCObject*) {
    this->onClose(nullptr);
    (void)texture_loader_bridge::openPopup();
}

void PackDownloadPopup::onSkip(CCObject*) {
    if (m_triggeredByMissingPack) {
        ExtraHighManager::get().setPackPromptDismissed(true);
    }
    auto cb = std::move(m_onSkipOrContinue);
    m_invokedContinue = true;
    Popup::onClose(nullptr);
    if (cb) {
        cb();
    }
}

void PackDownloadPopup::onCancelDownload(CCObject*) {
    if (m_state) {
        m_state->abortNetwork();
    }
    showPromptView("Download cancelled.");
}

void PackDownloadPopup::onClose(CCObject* sender) {
    if (m_downloading && m_state) {
        m_state->abortNetwork();
        m_downloading = false;
        this->unschedule(schedule_selector(PackDownloadPopup::pollDownloadProgress));
    }
    // Closing via X / Escape backs out cleanly without forcing a reload or suppressing future prompts.
    m_onSkipOrContinue = nullptr;
    Popup::onClose(sender);
}

void PackDownloadPopup::keyBackClicked() {
    this->onClose(nullptr);
}

void PackDownloadPopup::pollDownloadProgress(float) {
    if (!m_state) return;

    auto phase = static_cast<DownloadPhase>(m_state->phase.load(std::memory_order_acquire));
    if (m_statusLabel) {
        auto st = m_state->getStatus();
        if (!st.empty()) m_statusLabel->setString(st.c_str());
    }

    switch (phase) {
        case DownloadPhase::CheckingRelease: {
            if (m_statsLabel) m_statsLabel->setString("Contacting GitHub Releases API...");
            if (m_percentLabel) m_percentLabel->setString("...");
            break;
        }
        case DownloadPhase::Downloading: {
            uint64_t dl = m_state->downloadedBytes.load(std::memory_order_acquire);
            uint64_t tot = m_state->totalBytes.load(std::memory_order_acquire);
            double bps = m_state->bytesPerSecond.load(std::memory_order_acquire);

            float frac = 0.f;
            if (tot > 0) {
                frac = std::clamp(static_cast<float>(dl) / static_cast<float>(tot), 0.f, 1.f);
            }
            if (m_progressFill) {
                m_progressFill->setContentSize({
                    m_progressTrackInnerWidth * frac,
                    m_progressFill->getContentSize().height
                });
            }
            if (m_percentLabel) {
                if (tot > 0) {
                    m_percentLabel->setString(fmt::format("{:.0f}%", frac * 100.f).c_str());
                } else {
                    m_percentLabel->setString(formatBytes(dl).c_str());
                }
            }
            if (m_statsLabel) {
                std::string stats;
                if (tot > 0) {
                    stats = fmt::format("{} / {}", formatBytes(dl), formatBytes(tot));
                } else {
                    stats = formatBytes(dl);
                }
                if (bps > 1024.0) {
                    stats += fmt::format("  |  {}/s", formatBytes(static_cast<uint64_t>(bps)));
                    if (tot > dl) {
                        double eta = static_cast<double>(tot - dl) / bps;
                        stats += fmt::format("  |  ETA {}", formatEta(eta));
                    }
                }
                m_statsLabel->setString(stats.c_str());
            }
            break;
        }
        case DownloadPhase::Verifying: {
            if (m_progressFill) {
                m_progressFill->setContentSize({
                    m_progressTrackInnerWidth,
                    m_progressFill->getContentSize().height
                });
            }
            if (m_percentLabel) m_percentLabel->setString("100%");
            if (m_statsLabel) m_statsLabel->setString("Checking integrity...");
            break;
        }
        case DownloadPhase::Extracting: {
            uint32_t done = m_state->extractedFiles.load(std::memory_order_acquire);
            uint32_t tot = m_state->totalFiles.load(std::memory_order_acquire);
            float frac = (tot > 0)
                ? std::clamp(static_cast<float>(done) / static_cast<float>(tot), 0.f, 1.f)
                : 0.f;
            if (m_progressFill) {
                m_progressFill->setContentSize({
                    m_progressTrackInnerWidth * frac,
                    m_progressFill->getContentSize().height
                });
            }
            if (m_percentLabel) {
                m_percentLabel->setString(fmt::format("{:.0f}%", frac * 100.f).c_str());
            }
            if (m_statsLabel) {
                m_statsLabel->setString(
                    tot > 0
                        ? fmt::format("Extracting {} / {} files...", done, tot).c_str()
                        : "Opening archive..."
                );
            }
            break;
        }
        case DownloadPhase::Succeeded: {
            std::filesystem::path installed;
            {
                std::lock_guard lock(m_state->textMutex);
                installed = m_state->installedDir;
            }
            m_downloading = false;
            this->unschedule(schedule_selector(PackDownloadPopup::pollDownloadProgress));
            finishAndReload(installed);
            break;
        }
        case DownloadPhase::Cancelled: {
            showPromptView("Download cancelled.");
            break;
        }
        case DownloadPhase::Failed: {
            std::string err = m_state->getError();
            log::warn("[ExtraHigh] 8x pack download failed: {}", err);
            showPromptView(err);
            break;
        }
        case DownloadPhase::Idle:
            break;
    }
}

void PackDownloadPopup::finishAndReload(std::filesystem::path const& installedDir) {
    auto& mgr = ExtraHighManager::get();
    mgr.setManagedPackPath(installedDir);

    auto cb = std::move(m_onSkipOrContinue);
    m_invokedContinue = true;
    Popup::onClose(nullptr);

    // If invoked from VideoOptionsLayer::onApply, let that callback finish applying Extra High
    // together with any pending resolution/fullscreen changes in a single reload.
    if (cb) {
        cb();
        return;
    }

    mgr.setExtraHighEnabled(true);
    mgr.setLoadingGuard(true);

    if (auto* gm = GameManager::sharedState()) {
        gm->m_texQuality = ExtraHighManager::kVanillaHighQuality;
        if (auto* director = CCDirector::sharedDirector()) {
            director->updateContentScale(kTextureQualityHigh);
        }
        mgr.clearPendingTextureReload();
        gm->reloadAll(false, false, false, false, false);
    } else if (auto* notif = Notification::create(
            "Vanilla Extra High (8x) installed! Reload textures to apply.",
            NotificationIcon::Success,
            NOTIFICATION_LONG_TIME
        )) {
        notif->show();
    }
}

namespace extra_high_internal {
    void showPackDownloadPopup(
        bool triggeredByMissingPack,
        geode::Function<void()> onSkipOrContinue
    ) {
        if (g_popupOpen.exchange(true, std::memory_order_acq_rel)) {
            if (onSkipOrContinue) {
                onSkipOrContinue();
            }
            return;
        }

        auto* popup = PackDownloadPopup::create(
            triggeredByMissingPack, std::move(onSkipOrContinue)
        );
        if (popup) {
            popup->show();
        } else {
            g_popupOpen.store(false, std::memory_order_release);
            if (onSkipOrContinue) {
                onSkipOrContinue();
            }
        }
    }

    void cancelActivePackDownload() {
        std::function<void()> abortFn;
        {
            std::lock_guard lock(g_activeDownloadMutex);
            if (!g_activeDownloadCancelToken.expired()) {
                abortFn = g_activeDownloadAbortFn;
            }
        }
        if (abortFn) {
            abortFn();
        }
    }
}
