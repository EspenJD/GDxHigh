#include "FastPng.hpp"

#include <libdeflate.h>

#include <cstring>
#include <limits>
#include <new>

#include <emmintrin.h>

namespace {
    constexpr size_t kHeaderSize = 8 + 8 + 13 + 4; // signature + IHDR chunk
    constexpr uint32_t kMaxDimension = 32768;

    uint32_t readBE32(uint8_t const* p) {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    }

    __m128i loadPixel(uint8_t const* p) {
        int value;
        std::memcpy(&value, p, 4);
        return _mm_cvtsi32_si128(value);
    }

    void storePixel(uint8_t* p, __m128i pixel) {
        int const value = _mm_cvtsi128_si32(pixel);
        std::memcpy(p, &value, 4);
    }

    __m128i abs16(__m128i v) {
        return _mm_max_epi16(v, _mm_sub_epi16(_mm_setzero_si128(), v));
    }

    __m128i select(__m128i mask, __m128i a, __m128i b) {
        return _mm_or_si128(_mm_and_si128(mask, a), _mm_andnot_si128(mask, b));
    }

    // The unfilter functions run in place: `dst` may start up to `row + 1` bytes before `src`.
    void unfilterSub(uint8_t* dst, uint8_t const* src, size_t stride) {
        __m128i left = _mm_setzero_si128();
        for (size_t x = 0; x < stride; x += 4) {
            left = _mm_add_epi8(left, loadPixel(src + x));
            storePixel(dst + x, left);
        }
    }

    void unfilterUp(uint8_t* dst, uint8_t const* src, uint8_t const* up, size_t stride) {
        size_t x = 0;
        for (; x + 16 <= stride; x += 16) {
            __m128i const s = _mm_loadu_si128(reinterpret_cast<__m128i const*>(src + x));
            __m128i const u = _mm_loadu_si128(reinterpret_cast<__m128i const*>(up + x));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), _mm_add_epi8(s, u));
        }
        for (; x < stride; ++x) dst[x] = static_cast<uint8_t>(src[x] + up[x]);
    }

    void unfilterAverage(uint8_t* dst, uint8_t const* src, uint8_t const* up, size_t stride) {
        __m128i const one = _mm_set1_epi8(1);
        __m128i left = _mm_setzero_si128();
        for (size_t x = 0; x < stride; x += 4) {
            __m128i const above = loadPixel(up + x);
            // _mm_avg_epu8 rounds up, PNG rounds down.
            __m128i avg = _mm_avg_epu8(left, above);
            avg = _mm_sub_epi8(avg, _mm_and_si128(_mm_xor_si128(left, above), one));
            left = _mm_add_epi8(avg, loadPixel(src + x));
            storePixel(dst + x, left);
        }
    }

    void unfilterPaeth(uint8_t* dst, uint8_t const* src, uint8_t const* up, size_t stride) {
        __m128i const zero = _mm_setzero_si128();
        __m128i left = zero;
        __m128i upLeft = zero;
        for (size_t x = 0; x < stride; x += 4) {
            __m128i const above = _mm_unpacklo_epi8(loadPixel(up + x), zero);
            __m128i pa = _mm_sub_epi16(above, upLeft);
            __m128i pb = _mm_sub_epi16(left, upLeft);
            __m128i const pc = abs16(_mm_add_epi16(pa, pb));
            pa = abs16(pa);
            pb = abs16(pb);
            __m128i const smallest = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
            __m128i const nearest = select(
                _mm_cmpeq_epi16(smallest, pa), left,
                select(_mm_cmpeq_epi16(smallest, pb), above, upLeft)
            );
            upLeft = above;
            __m128i const raw = _mm_unpacklo_epi8(loadPixel(src + x), zero);
            left = _mm_and_si128(_mm_add_epi16(raw, nearest), _mm_set1_epi16(0xFF));
            storePixel(dst + x, _mm_packus_epi16(left, left));
        }
    }

    // floor(c * a / 255), exactly like ImagePlus. (Stock Cocos uses c * (a + 1) >> 8, which is at most
    // 1 higher.) For the products of two bytes, x / 255 is the same as (x + 1 + (x >> 8)) >> 8.
    void premultiplyRow(uint8_t* row, size_t stride) {
        __m128i const zero = _mm_setzero_si128();
        __m128i const one = _mm_set1_epi16(1);
        __m128i const alphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        size_t x = 0;
        for (; x + 16 <= stride; x += 16) {
            auto* p = reinterpret_cast<__m128i*>(row + x);
            __m128i const px = _mm_loadu_si128(p);
            __m128i const alphaBits = _mm_and_si128(px, alphaMask);
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(alphaBits, alphaMask)) == 0xFFFF) continue;

            auto scale = [&](__m128i wide) {
                __m128i alpha = _mm_shufflelo_epi16(wide, _MM_SHUFFLE(3, 3, 3, 3));
                alpha = _mm_shufflehi_epi16(alpha, _MM_SHUFFLE(3, 3, 3, 3));
                __m128i const product = _mm_mullo_epi16(wide, alpha);
                return _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(product, one), _mm_srli_epi16(product, 8)), 8
                );
            };
            __m128i const scaled = _mm_packus_epi16(
                scale(_mm_unpacklo_epi8(px, zero)), scale(_mm_unpackhi_epi8(px, zero))
            );
            _mm_storeu_si128(p, _mm_or_si128(_mm_andnot_si128(alphaMask, scaled), alphaBits));
        }
        for (; x < stride; x += 4) {
            unsigned const a = row[x + 3];
            for (size_t c = 0; c < 3; ++c) row[x + c] = static_cast<uint8_t>(row[x + c] * a / 255);
        }
    }

    // Moves the contents of all IDAT chunks to the front of `data`. Returns their total size, or 0 if
    // the chunk layout is broken or the file is something this decoder does not handle.
    size_t gatherImageData(uint8_t* data, size_t size) {
        size_t pos = kHeaderSize;
        size_t total = 0;
        while (size - pos >= 12) {
            size_t const length = readBE32(data + pos);
            uint8_t const* type = data + pos + 4;
            if (length > size - pos - 12) return 0;

            if (std::memcmp(type, "IDAT", 4) == 0) {
                std::memmove(data + total, data + pos + 8, length);
                total += length;
            } else if (std::memcmp(type, "IEND", 4) == 0) {
                return total;
            } else if (std::memcmp(type, "acTL", 4) == 0) {
                return 0; // Animated: ImagePlus handles these.
            }
            pos += length + 12;
        }
        return 0; // Truncated
    }

    struct DecompressorDeleter {
        void operator()(libdeflate_decompressor* d) const { libdeflate_free_decompressor(d); }
    };
}

namespace fast_png {
    bool readHeader(uint8_t const* data, size_t size, uint32_t& outWidth, uint32_t& outHeight) {
        static constexpr uint8_t kStart[16] = {
            0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R'
        };
        if (size < kHeaderSize || std::memcmp(data, kStart, sizeof(kStart)) != 0) return false;

        outWidth = readBE32(data + 16);
        outHeight = readBE32(data + 20);
        uint8_t const* format = data + 24;
        bool const isPlainRgba8 = format[0] == 8 && format[1] == 6 &&
                                  format[2] == 0 && format[3] == 0 && format[4] == 0;
        return isPlainRgba8 && outWidth > 0 && outHeight > 0 &&
               outWidth <= kMaxDimension && outHeight <= kMaxDimension;
    }

    Image decode(uint8_t* data, size_t size) {
        Image image;
        if (!readHeader(data, size, image.width, image.height)) return {};

        size_t const compressedSize = gatherImageData(data, size);
        if (compressedSize == 0) return {};

        // Each stored row is one filter byte followed by the pixels. Rows are unfiltered in place, so
        // the same buffer (`height` bytes larger than the image) serves as input and output.
        size_t const stride = static_cast<size_t>(image.width) * 4;
        size_t const rawSize = (stride + 1) * image.height;
        image.pixels.reset(new (std::nothrow) uint8_t[rawSize]);
        if (!image.pixels) return {};

        std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> inflater(libdeflate_alloc_decompressor());
        // Also verifies the Adler-32 checksum, and fails if the output is not exactly `rawSize` bytes.
        if (!inflater || libdeflate_zlib_decompress(
                inflater.get(), data, compressedSize, image.pixels.get(), rawSize, nullptr
            ) != LIBDEFLATE_SUCCESS) {
            return {};
        }

        uint8_t* const base = image.pixels.get();
        // The row above has to stay straight alpha until the row below is unfiltered, so
        // premultiplying lags one row behind.
        for (size_t y = 0; y < image.height; ++y) {
            uint8_t const* src = base + y * (stride + 1);
            uint8_t const filter = *src++;
            uint8_t* dst = base + y * stride;
            uint8_t const* up = y > 0 ? dst - stride : nullptr;

            switch (filter) {
                case 0: std::memmove(dst, src, stride); break;
                case 1: unfilterSub(dst, src, stride); break;
                case 2:
                    if (up) unfilterUp(dst, src, up, stride);
                    else std::memmove(dst, src, stride);
                    break;
                // The first row has nothing above it. Files that still use these filters there are
                // valid but very rare, so leave them to the regular decoder.
                case 3: if (!up) return {}; unfilterAverage(dst, src, up, stride); break;
                case 4: if (!up) return {}; unfilterPaeth(dst, src, up, stride); break;
                default: return {};
            }
            if (up) premultiplyRow(dst - stride, stride);
        }
        premultiplyRow(base + (image.height - 1) * stride, stride);
        return image;
    }
}
