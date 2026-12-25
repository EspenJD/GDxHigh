#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

// Minimal PNG decoder for the one format -xuhd assets use: 8-bit RGBA, non-interlaced, one image.
// Everything else (and anything damaged) is declined, so the caller can hand the file to the regular
// Cocos / ImagePlus loader, which also keeps their error handling in charge.
namespace fast_png {
    struct Image {
        // Premultiplied RGBA8, `width * height * 4` bytes. Allocated with new[], because CCImage takes
        // ownership of the buffer and releases it with delete[].
        std::unique_ptr<uint8_t[]> pixels;
        uint32_t width = 0;
        uint32_t height = 0;

        explicit operator bool() const { return pixels != nullptr; }
        size_t byteSize() const { return static_cast<size_t>(width) * height * 4; }
    };

    // Reads only the header. Returns false if `decode` would decline the image for its format.
    bool readHeader(uint8_t const* data, size_t size, uint32_t& outWidth, uint32_t& outHeight);

    // Decodes a whole file. `data` is used as scratch space and is garbage afterwards.
    // Thread-safe. Returns an empty image if the file is declined.
    Image decode(uint8_t* data, size_t size);
}
