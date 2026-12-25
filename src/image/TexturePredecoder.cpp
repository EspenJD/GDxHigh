#include "TexturePredecoder.hpp"

#include "../ExtraHighManager.hpp"

#include <algorithm>
#include <condition_variable>
#include <thread>
#include <unordered_map>

#include <Windows.h>

namespace {
    // Enough to stay ahead of the main thread. The largest sheet alone takes about as long as all
    // others together on this many threads, so more would not finish earlier.
    constexpr unsigned kMaxWorkers = 6;
    constexpr uint64_t kMaxBudget = 1536ull * 1024 * 1024;

    struct FileStamp {
        uint64_t size = 0;
        uint64_t writeTime = 0;
        bool operator==(FileStamp const&) const = default;
    };

    struct HandleCloser {
        void operator()(HANDLE handle) const { CloseHandle(handle); }
    };

    struct LoadedFile {
        std::unique_ptr<uint8_t[]> data;
        size_t size = 0;
        FileStamp stamp;
    };

    FileStamp makeStamp(DWORD sizeHigh, DWORD sizeLow, FILETIME const& time) {
        return {
            (static_cast<uint64_t>(sizeHigh) << 32) | sizeLow,
            (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime
        };
    }

    FileStamp readStamp(std::string const& path) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(ExtraHighManager::toNativePath(path).c_str(), GetFileExInfoStandard, &info)) {
            return {};
        }
        return makeStamp(info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime);
    }

    LoadedFile readFile(std::string const& path) {
        HANDLE const raw = CreateFileW(
            ExtraHighManager::toNativePath(path).c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr
        );
        if (raw == INVALID_HANDLE_VALUE) return {};
        std::unique_ptr<void, HandleCloser> const handle(raw);

        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(raw, &info) || info.nFileSizeHigh != 0 || info.nFileSizeLow == 0) {
            return {};
        }

        LoadedFile file;
        file.size = info.nFileSizeLow;
        file.stamp = makeStamp(info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime);
        file.data.reset(new (std::nothrow) uint8_t[file.size]);
        DWORD bytesRead = 0;
        if (!file.data || !ReadFile(raw, file.data.get(), info.nFileSizeLow, &bytesRead, nullptr) ||
            bytesRead != info.nFileSizeLow) {
            return {};
        }
        return file;
    }

    fast_png::Image decodeFile(std::string const& path) {
        LoadedFile file = readFile(path);
        return file.data ? fast_png::decode(file.data.get(), file.size) : fast_png::Image{};
    }

    // Never holds more than a quarter of the memory that is free right now.
    uint64_t chooseBudget() {
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status)) return kMaxBudget / 4;
        return std::min<uint64_t>(kMaxBudget, status.ullAvailPhys / 4);
    }
}

struct TexturePredecoder::Session {
    enum class State { Queued, Decoding, Done, Taken };

    struct Job {
        std::string path;
        State state = State::Queued;
        bool wanted = false; // The main thread is waiting for it.
        FileStamp stamp;
        fast_png::Image image;
    };

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Job> jobs;
    std::unordered_map<std::string, size_t> indexByPath;
    size_t nextJob = 0;
    uint64_t heldBytes = 0; // Reserved by jobs that are being decoded or waiting to be taken.
    uint64_t budget = 0;
    bool stopped = false;
};

TexturePredecoder& TexturePredecoder::get() {
    // Never destroyed: workers may still be running while the game exits.
    static auto* instance = new TexturePredecoder();
    return *instance;
}

void TexturePredecoder::start(std::vector<std::string> paths) {
    auto session = std::make_shared<Session>();
    session->jobs.reserve(paths.size());
    for (auto& path : paths) {
        if (path.empty() || !session->indexByPath.emplace(path, session->jobs.size()).second) continue;
        session->jobs.push_back({.path = std::move(path)});
    }

    if (this->isAlreadyDecoding(*session)) return;
    this->stop();
    if (session->jobs.empty()) return;

    session->budget = chooseBudget();
    {
        std::lock_guard lock(m_mutex);
        m_session = session;
    }

    unsigned const cores = std::max(2u, std::thread::hardware_concurrency());
    size_t const workers = std::min<size_t>(std::min(kMaxWorkers, cores - 1), session->jobs.size());
    for (size_t i = 0; i < workers; ++i) {
        try {
            std::thread(&TexturePredecoder::runWorker, session).detach();
        } catch (std::system_error const&) {
            break; // `take` decodes whatever the workers do not get to.
        }
    }
}

bool TexturePredecoder::isAlreadyDecoding(Session const& wanted) {
    std::shared_ptr<Session> current;
    {
        std::lock_guard lock(m_mutex);
        current = m_session;
    }
    if (!current) return false;

    std::lock_guard lock(current->mutex);
    return std::ranges::equal(current->jobs, wanted.jobs, [](auto const& a, auto const& b) {
        return a.path == b.path && a.state != Session::State::Taken;
    });
}

void TexturePredecoder::stop() {
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(m_mutex);
        session = std::move(m_session);
        m_session = nullptr;
    }
    if (!session) return;

    std::vector<fast_png::Image> unused; // Freed after unlocking
    std::lock_guard lock(session->mutex);
    session->stopped = true;
    for (auto& job : session->jobs) {
        if (job.image) unused.push_back(std::move(job.image));
    }
    session->changed.notify_all();
}

fast_png::Image TexturePredecoder::take(std::string const& path) {
    using State = Session::State;

    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(m_mutex);
        session = m_session;
    }
    if (!session) return decodeFile(path);

    std::unique_lock lock(session->mutex);
    auto const it = session->indexByPath.find(path);
    if (it == session->indexByPath.end() || session->jobs[it->second].state == State::Taken) {
        lock.unlock();
        return decodeFile(path);
    }

    auto& job = session->jobs[it->second];
    if (job.state == State::Queued) {
        job.state = State::Taken;
        lock.unlock();
        return decodeFile(path);
    }

    job.wanted = true;
    session->changed.notify_all();
    session->changed.wait(lock, [&] { return job.state == State::Done || session->stopped; });

    fast_png::Image image = std::move(job.image);
    FileStamp const stamp = job.stamp;
    if (job.state == State::Done) {
        job.state = State::Taken;
        session->heldBytes -= image.byteSize();
        session->changed.notify_all();
    }
    lock.unlock();

    // Empty if the session was stopped, or if the file was declined (then this declines it again).
    // The stamp only differs if the file was replaced after it was decoded.
    if (!image || readStamp(path) != stamp) return decodeFile(path);
    return image;
}

void TexturePredecoder::runWorker(std::shared_ptr<Session> session) {
    using State = Session::State;

    std::unique_lock lock(session->mutex);
    while (!session->stopped) {
        while (session->nextJob < session->jobs.size() &&
               session->jobs[session->nextJob].state != State::Queued) {
            ++session->nextJob;
        }
        if (session->nextJob == session->jobs.size()) return;

        auto& job = session->jobs[session->nextJob++];
        job.state = State::Decoding;
        lock.unlock();

        LoadedFile file = readFile(job.path);
        uint32_t width = 0;
        uint32_t height = 0;
        bool const decodable = file.data && fast_png::readHeader(file.data.get(), file.size, width, height);
        uint64_t const bytes = decodable ? static_cast<uint64_t>(width) * height * 4 : 0;

        lock.lock();
        session->changed.wait(lock, [&] {
            return session->stopped || job.wanted || session->heldBytes + bytes <= session->budget;
        });
        if (session->stopped) return;
        session->heldBytes += bytes;
        lock.unlock();

        fast_png::Image image;
        if (decodable) image = fast_png::decode(file.data.get(), file.size);
        file.data.reset();

        lock.lock();
        if (session->stopped) return; // `image` is freed here.
        if (!image) session->heldBytes -= bytes;
        job.image = std::move(image);
        job.stamp = file.stamp;
        job.state = State::Done;
        session->changed.notify_all();
    }
}
