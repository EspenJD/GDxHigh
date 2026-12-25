#pragma once

#include "FastPng.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Decodes the big -xuhd textures on worker threads while the game is still starting up (or reloading),
// so the main thread only has to upload them. Thread-safe.
//
// Purely an accelerator: which file gets loaded is still decided by the regular path resolution. A
// texture that was not decoded in advance is decoded when it is asked for, and wrong guesses are only
// wasted work. Buffers are handed over (never copied), and `stop` frees the ones nobody asked for.
class TexturePredecoder {
public:
    static TexturePredecoder& get();

    // Starts decoding `paths` in order, replacing whatever an earlier call left behind. Does nothing if
    // exactly these are being decoded already: GD calls AppDelegate::setupGLView twice while starting.
    void start(std::vector<std::string> paths);

    // Frees all buffers that were not taken. Decodes still running are thrown away when they finish.
    void stop();

    // Returns the decoded texture, waiting for it or decoding it on this thread if necessary.
    // Empty if the file cannot be read or has to be decoded by the regular loader.
    fast_png::Image take(std::string const& path);

private:
    struct Session;

    bool isAlreadyDecoding(Session const& wanted);

    static void runWorker(std::shared_ptr<Session> session);

    std::mutex m_mutex;
    std::shared_ptr<Session> m_session;
};
