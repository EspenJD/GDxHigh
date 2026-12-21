// Native C++ port of Texture-Manager-2 (release/0.5.1) image_alpha.rs,
// image_finish.rs, and bleed_transparent_rgb for high-speed batch upscaling.
// Build: clang-cl /std:c++17 /O2 /EHsc /LD tm2_finish.cpp /Fe:bin/tm2_finish.dll

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace {

inline uint8_t pixel_luma(const uint8_t* p) {
    return static_cast<uint8_t>((uint32_t(p[0]) + uint32_t(p[1]) + uint32_t(p[2])) / 3u);
}

inline uint8_t pixel_chroma(const uint8_t* p) {
    uint8_t mx = std::max({p[0], p[1], p[2]});
    uint8_t mn = std::min({p[0], p[1], p[2]});
    return static_cast<uint8_t>(mx - mn);
}

inline uint8_t channel_max(const uint8_t* p) {
    return std::max({p[0], p[1], p[2]});
}

inline bool is_ink_black(const uint8_t* p, uint8_t min_alpha) {
    if (p[3] < min_alpha) return false;
    return pixel_luma(p) <= 24 && pixel_chroma(p) <= 16;
}

inline bool is_white_rgb(const uint8_t* p) {
    return pixel_luma(p) >= 200 && pixel_chroma(p) <= 24;
}

inline uint8_t clamp_u8_round(float v) {
    float r = std::round(v);
    if (r < 0.0f) return 0;
    if (r > 255.0f) return 255;
    return static_cast<uint8_t>(r);
}

inline bool pixel_is_outside_bg(const uint8_t* p) {
    return p[3] < 8;
}

bool ink_pixel_faces_outside(const uint8_t* img, int w, int h, int x, int y) {
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int nx = x + dx;
            int ny = y + dy;
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) return true;
            if (pixel_is_outside_bg(img + (size_t(ny) * w + nx) * 4)) return true;
        }
    }
    return false;
}

void bleed_transparent_rgb_impl(uint8_t* img, int w, int h, int max_passes_override) {
    if (w <= 0 || h <= 0) return;
    const size_t len = size_t(w) * size_t(h);
    std::vector<uint8_t> filled(len, 0);
    std::vector<uint8_t> rgb(len * 3);

    int min_x = w, min_y = h, max_x = -1, max_y = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = size_t(y) * w + x;
            const uint8_t* p = img + i * 4;
            rgb[i * 3 + 0] = p[0];
            rgb[i * 3 + 1] = p[1];
            rgb[i * 3 + 2] = p[2];
            if (p[3] > 8) {
                filled[i] = 1;
                if (x < min_x) min_x = x;
                if (y < min_y) min_y = y;
                if (x > max_x) max_x = x;
                if (y > max_y) max_y = y;
            }
        }
    }
    if (min_x > max_x) return;

    int default_passes = std::min(std::max(w, h), 20);
    int max_passes = (max_passes_override > 0) ? std::min(std::max(w, h), max_passes_override) : default_passes;

    int x0 = std::max(0, min_x - max_passes);
    int y0 = std::max(0, min_y - max_passes);
    int x1 = std::min(w - 1, max_x + max_passes);
    int y1 = std::min(h - 1, max_y + max_passes);

    std::vector<uint8_t> next_filled = filled;
    std::vector<uint8_t> next_rgb = rgb;

    constexpr int kOffsets[8][2] = {
        {-1, 0}, {1, 0}, {0, -1}, {0, 1},
        {-1, -1}, {1, -1}, {-1, 1}, {1, 1}
    };

    for (int pass = 0; pass < max_passes; ++pass) {
        bool changed = false;
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                size_t i = size_t(y) * w + x;
                if (filled[i]) continue;
                uint32_t r = 0, g = 0, b = 0, n = 0;
                for (const auto& off : kOffsets) {
                    int nx = x + off[0];
                    int ny = y + off[1];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    size_t ui = size_t(ny) * w + nx;
                    if (!filled[ui]) continue;
                    r += rgb[ui * 3 + 0];
                    g += rgb[ui * 3 + 1];
                    b += rgb[ui * 3 + 2];
                    ++n;
                }
                if (n == 0) continue;
                next_rgb[i * 3 + 0] = static_cast<uint8_t>(r / n);
                next_rgb[i * 3 + 1] = static_cast<uint8_t>(g / n);
                next_rgb[i * 3 + 2] = static_cast<uint8_t>(b / n);
                next_filled[i] = 1;
                changed = true;
            }
        }
        rgb.swap(next_rgb);
        filled.swap(next_filled);
        if (!changed) break;
        next_rgb = rgb;
        next_filled = filled;
    }

    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            size_t i = size_t(y) * w + x;
            uint8_t* p = img + i * 4;
            p[0] = rgb[i * 3 + 0];
            p[1] = rgb[i * 3 + 1];
            p[2] = rgb[i * 3 + 2];
        }
    }
}

void clear_orthogonally_isolated_impl(uint8_t* img, int w, int h) {
    if (w <= 0 || h <= 0) return;
    const size_t bytes = size_t(w) * size_t(h) * 4;
    std::vector<uint8_t> src(img, img + bytes);
    const size_t stride = size_t(w) * 4;

    for (int y = 0; y < h; ++y) {
        size_t row = size_t(y) * stride;
        for (int x = 0; x < w; ++x) {
            size_t i = row + size_t(x) * 4;
            if (src[i + 3] == 0) continue;
            bool left  = (x > 0)     && (src[i - 1] > 0);
            bool right = (x + 1 < w) && (src[i + 7] > 0);
            bool up    = (y > 0)     && (src[i - stride + 3] > 0);
            bool down  = (y + 1 < h) && (src[i + stride + 3] > 0);
            if (!(left || right || up || down)) {
                img[i + 0] = 0;
                img[i + 1] = 0;
                img[i + 2] = 0;
                img[i + 3] = 0;
            }
        }
    }
}

float hard_edge_weight(const uint8_t* img, int w, int h, int x, int y, uint8_t min_alpha) {
    uint8_t lumas[9];
    int n = 0;
    uint8_t min_l = 255;
    uint8_t max_l = 0;
    uint32_t ink_n = 0;

    for (int dy = -1; dy <= 1; ++dy) {
        int ny = y + dy;
        if (ny < 0 || ny >= h) continue;
        for (int dx = -1; dx <= 1; ++dx) {
            int nx = x + dx;
            if (nx < 0 || nx >= w) continue;
            const uint8_t* p = img + (size_t(ny) * w + nx) * 4;
            bool ink = is_ink_black(p, min_alpha);
            if (ink) ++ink_n;
            uint8_t l = (p[3] < min_alpha || ink) ? 0 : pixel_luma(p);
            lumas[n++] = l;
            if (l < min_l) min_l = l;
            if (l > max_l) max_l = l;
        }
    }
    if (n < 3) return 0.0f;
    uint8_t range = static_cast<uint8_t>(max_l - min_l);
    if (range < 28) return 0.0f;

    uint8_t lo = static_cast<uint8_t>(min_l + range / 3);
    uint8_t hi = static_cast<uint8_t>(max_l - range / 3);
    uint32_t low_n = 0, mid_n = 0, high_n = 0;
    for (int i = 0; i < n; ++i) {
        if (lumas[i] <= lo) ++low_n;
        else if (lumas[i] >= hi) ++high_n;
        else ++mid_n;
    }
    if (mid_n * 2 >= static_cast<uint32_t>(n)) return 0.0f;

    float weight = (low_n == 0 || high_n == 0)
        ? 0.12f
        : std::clamp(1.0f - (float(mid_n) / float(n)) * 2.0f, 0.0f, 1.0f);
    if (ink_n > 0 && high_n > 0) {
        return std::max(weight, 0.5f);
    }
    return weight;
}

void gaussian_blur_rgb(const uint8_t* src, uint8_t* dst, int w, int h, float sigma) {
    // Separable Gaussian matching image::imageops::blur (sigma = 0.5 -> radius = 2)
    int radius = std::max(1, static_cast<int>(std::ceil(3.0f * sigma)));
    int klen = radius * 2 + 1;
    std::vector<float> kernel(klen);
    float sum = 0.0f;
    float denom = 2.0f * sigma * sigma;
    for (int i = -radius; i <= radius; ++i) {
        float v = std::exp(-float(i * i) / denom);
        kernel[i + radius] = v;
        sum += v;
    }
    for (float& v : kernel) v /= sum;

    std::vector<float> tmp(size_t(w) * size_t(h) * 3);
    // Horizontal pass
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            for (int k = -radius; k <= radius; ++k) {
                int sx = std::clamp(x + k, 0, w - 1);
                const uint8_t* p = src + (size_t(y) * w + sx) * 4;
                float kw = kernel[k + radius];
                r += p[0] * kw;
                g += p[1] * kw;
                b += p[2] * kw;
            }
            size_t o = (size_t(y) * w + x) * 3;
            tmp[o + 0] = r;
            tmp[o + 1] = g;
            tmp[o + 2] = b;
        }
    }
    // Vertical pass
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            for (int k = -radius; k <= radius; ++k) {
                int sy = std::clamp(y + k, 0, h - 1);
                const float* p = tmp.data() + (size_t(sy) * w + x) * 3;
                float kw = kernel[k + radius];
                r += p[0] * kw;
                g += p[1] * kw;
                b += p[2] * kw;
            }
            uint8_t* outp = dst + (size_t(y) * w + x) * 4;
            outp[0] = clamp_u8_round(r);
            outp[1] = clamp_u8_round(g);
            outp[2] = clamp_u8_round(b);
            outp[3] = src[(size_t(y) * w + x) * 4 + 3];
        }
    }
}

void sharpen_ai_upscaled_impl(uint8_t* img, int w, int h, float amount) {
    constexpr float GAUSS_AMOUNT = 1.65f;
    constexpr float GAUSS_SIGMA = 0.5f;
    constexpr float LOCAL_AMOUNT = 0.7f;
    constexpr uint8_t MIN_ALPHA = 8;

    amount = std::clamp(amount, 0.0f, 1.0f);
    if (w < 3 || h < 3 || amount <= 0.0f) return;

    const size_t len = size_t(w) * size_t(h);
    std::vector<uint8_t> blurred(len * 4);
    gaussian_blur_rgb(img, blurred.data(), w, h, GAUSS_SIGMA);

    std::vector<float> weights(len, 0.0f);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (img[idx * 4 + 3] < MIN_ALPHA) continue;
            weights[idx] = hard_edge_weight(img, w, h, x, y, MIN_ALPHA);
        }
    }

    std::vector<uint8_t> pass(img, img + len * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            const uint8_t* src = img + idx * 4;
            if (src[3] < MIN_ALPHA) continue;
            float weight = weights[idx];
            if (weight <= 0.0f) continue;
            bool ink = is_ink_black(src, MIN_ALPHA);
            const uint8_t* b = blurred.data() + idx * 4;
            uint8_t* dst = pass.data() + idx * 4;
            for (int c = 0; c < 3; ++c) {
                float v = float(src[c]) + (float(src[c]) - float(b[c])) * GAUSS_AMOUNT * amount * weight;
                if (ink) v = std::min(v, float(src[c]));
                dst[c] = clamp_u8_round(v);
            }
            dst[3] = src[3];
        }
    }

    std::memcpy(img, pass.data(), len * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            const uint8_t* src = pass.data() + idx * 4;
            if (src[3] < MIN_ALPHA) continue;
            float weight = weights[idx];
            if (weight <= 0.0f) continue;
            bool ink = is_ink_black(src, MIN_ALPHA);

            float acc[3] = {0.0f, 0.0f, 0.0f};
            float n = 0.0f;
            for (int dy = -1; dy <= 1; ++dy) {
                int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = x + dx;
                    if (nx < 0 || nx >= w) continue;
                    const uint8_t* p = pass.data() + (size_t(ny) * w + nx) * 4;
                    if (p[3] < MIN_ALPHA) continue;
                    acc[0] += p[0];
                    acc[1] += p[1];
                    acc[2] += p[2];
                    n += 1.0f;
                }
            }
            if (n < 1.0f) continue;
            uint8_t* dst = img + idx * 4;
            for (int c = 0; c < 3; ++c) {
                float avg = acc[c] / n;
                float v = float(src[c]) + (float(src[c]) - avg) * LOCAL_AMOUNT * amount * weight;
                if (ink) v = std::min(v, float(src[c]));
                dst[c] = clamp_u8_round(v);
            }
            dst[3] = src[3];
        }
    }
}

// --- Icon contour smoothing (exact port of image_finish.rs) ---

struct Pt2 {
    float x, y;
};

bool is_mask_boundary(const std::vector<uint8_t>& mask, int w, int h, int x, int y) {
    if (!mask[size_t(y) * w + x]) return false;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int nx = x + dx;
            int ny = y + dy;
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) return true;
            if (!mask[size_t(ny) * w + nx]) return true;
        }
    }
    return false;
}

bool touches_true_8(const std::vector<uint8_t>& mask, int w, int h, int x, int y) {
    for (int dy = -1; dy <= 1; ++dy) {
        int ny = y + dy;
        if (ny < 0 || ny >= h) continue;
        for (int dx = -1; dx <= 1; ++dx) {
            int nx = x + dx;
            if (nx < 0 || nx >= w) continue;
            if (mask[size_t(ny) * w + nx]) return true;
        }
    }
    return false;
}

std::vector<Pt2> moore_trace_contour(
    const std::vector<uint8_t>& mask, int w, int h, int sx, int sy, int start_back
) {
    constexpr int DX[8] = {1, 1, 0, -1, -1, -1, 0, 1};
    constexpr int DY[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    std::vector<Pt2> contour;
    if (!mask[size_t(sy) * w + sx]) return contour;

    int cx = sx, cy = sy;
    int back = start_back % 8;
    const size_t limit = size_t(w) * size_t(h) * 2;

    while (true) {
        contour.push_back({float(cx) + 0.5f, float(cy) + 0.5f});
        bool found = false;
        int nx = 0, ny = 0, nd = 0;
        for (int k = 0; k < 8; ++k) {
            int d = (back + 1 + k) % 8;
            int tx = cx + DX[d];
            int ty = cy + DY[d];
            if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            if (mask[size_t(ty) * w + tx]) {
                nx = tx; ny = ty; nd = d;
                found = true;
                break;
            }
        }
        if (!found) break;
        back = (nd + 4) % 8;
        cx = nx; cy = ny;
        if (cx == sx && cy == sy) break;
        if (contour.size() >= limit) break;
    }
    if (contour.size() < 3) contour.clear();
    return contour;
}

bool contour_hugs_mask(const std::vector<Pt2>& contour, const std::vector<uint8_t>& mask, int w, int h) {
    if (contour.empty()) return false;
    uint32_t hugs = 0;
    for (const auto& pt : contour) {
        int x = std::clamp(static_cast<int>(std::floor(pt.x)), 0, w - 1);
        int y = std::clamp(static_cast<int>(std::floor(pt.y)), 0, h - 1);
        if (touches_true_8(mask, w, h, x, y)) ++hugs;
    }
    return size_t(hugs) * 2 >= contour.size();
}

std::vector<std::vector<Pt2>> extract_ink_contours(
    const std::vector<uint8_t>& mask, int w, int h, size_t min_len
) {
    std::vector<uint8_t> visited(mask.size(), 0);
    std::vector<std::vector<Pt2>> contours;
    std::vector<std::pair<int, int>> stack;
    std::vector<std::pair<int, int>> cells;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (!mask[idx] || visited[idx]) continue;
            stack.clear();
            cells.clear();
            stack.push_back({x, y});
            visited[idx] = 1;
            std::pair<int, int> start = {x, y};
            while (!stack.empty()) {
                auto [cx, cy] = stack.back();
                stack.pop_back();
                cells.push_back({cx, cy});
                if (cy < start.second || (cy == start.second && cx < start.first)) {
                    start = {cx, cy};
                }
                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        size_t nidx = size_t(ny) * w + nx;
                        if (mask[nidx] && !visited[nidx]) {
                            visited[nidx] = 1;
                            stack.push_back({nx, ny});
                        }
                    }
                }
            }
            if (cells.size() < min_len) continue;
            bool has_bnd = false;
            std::pair<int, int> bstart = start;
            for (const auto& c : cells) {
                if (is_mask_boundary(mask, w, h, c.first, c.second)) {
                    if (!has_bnd || c.second < bstart.second ||
                        (c.second == bstart.second && c.first < bstart.first)) {
                        bstart = c;
                        has_bnd = true;
                    }
                }
            }
            auto contour = moore_trace_contour(mask, w, h, bstart.first, bstart.second, 4);
            if (contour.size() >= min_len) {
                contours.push_back(std::move(contour));
            }
        }
    }
    return contours;
}

std::vector<std::vector<Pt2>> extract_secondary_holes(
    const uint8_t* img, const std::vector<uint8_t>& ink, int w, int h, size_t min_len
) {
    const size_t n = ink.size();
    std::vector<uint8_t> exterior(n, 0);
    std::vector<std::pair<int, int>> stack;

    for (int x = 0; x < w; ++x) {
        int ys[2] = {0, h - 1};
        for (int y : ys) {
            size_t idx = size_t(y) * w + x;
            if (!ink[idx] && !exterior[idx]) {
                exterior[idx] = 1;
                stack.push_back({x, y});
            }
        }
    }
    for (int y = 0; y < h; ++y) {
        int xs[2] = {0, w - 1};
        for (int x : xs) {
            size_t idx = size_t(y) * w + x;
            if (!ink[idx] && !exterior[idx]) {
                exterior[idx] = 1;
                stack.push_back({x, y});
            }
        }
    }
    constexpr int D4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    while (!stack.empty()) {
        auto [cx, cy] = stack.back();
        stack.pop_back();
        for (const auto& d : D4) {
            int nx = cx + d[0], ny = cy + d[1];
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
            size_t nidx = size_t(ny) * w + nx;
            if (!ink[nidx] && !exterior[nidx]) {
                exterior[nidx] = 1;
                stack.push_back({nx, ny});
            }
        }
    }

    std::vector<uint8_t> seen = exterior;
    std::vector<std::vector<Pt2>> holes;
    std::vector<std::pair<int, int>> queue;
    std::vector<std::pair<int, int>> cells;
    constexpr int DX8[8] = {1, 1, 0, -1, -1, -1, 0, 1};
    constexpr int DY8[8] = {0, 1, 1, 1, 0, -1, -1, -1};

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (ink[idx] || seen[idx]) continue;
            queue.clear();
            cells.clear();
            queue.push_back({x, y});
            seen[idx] = 1;
            bool has_fill = false;
            while (!queue.empty()) {
                auto [cx, cy] = queue.back();
                queue.pop_back();
                cells.push_back({cx, cy});
                const uint8_t* p = img + (size_t(cy) * w + cx) * 4;
                if (p[3] >= 128 && !is_ink_black(p, 1)) has_fill = true;
                for (const auto& d : D4) {
                    int nx = cx + d[0], ny = cy + d[1];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    size_t nidx = size_t(ny) * w + nx;
                    if (!ink[nidx] && !seen[nidx]) {
                        seen[nidx] = 1;
                        queue.push_back({nx, ny});
                    }
                }
            }
            if (has_fill || cells.size() < 4) continue;
            std::vector<uint8_t> hole_mask(n, 0);
            std::pair<int, int> start = cells[0];
            for (const auto& c : cells) {
                hole_mask[size_t(c.second) * w + c.first] = 1;
                if (c.second < start.second || (c.second == start.second && c.first < start.first)) {
                    start = c;
                }
            }
            bool found_start = false;
            int isx = 0, isy = 0, iback = 0;
            for (int d = 0; d < 8; ++d) {
                int nx = start.first + DX8[d];
                int ny = start.second + DY8[d];
                if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                if (ink[size_t(ny) * w + nx]) {
                    isx = nx; isy = ny; iback = (d + 4) % 8;
                    found_start = true;
                    break;
                }
            }
            if (found_start) {
                auto contour = moore_trace_contour(ink, w, h, isx, isy, iback);
                if (contour.size() >= min_len && contour_hugs_mask(contour, hole_mask, w, h)) {
                    holes.push_back(std::move(contour));
                }
            }
        }
    }
    return holes;
}

float turning_angle_deg(Pt2 a, Pt2 b, Pt2 c) {
    float v1x = b.x - a.x, v1y = b.y - a.y;
    float v2x = c.x - b.x, v2y = c.y - b.y;
    float n1 = std::sqrt(v1x * v1x + v1y * v1y);
    float n2 = std::sqrt(v2x * v2x + v2y * v2y);
    if (n1 < 1e-6f || n2 < 1e-6f) return 0.0f;
    float cs = std::clamp((v1x * v2x + v1y * v2y) / (n1 * n2), -1.0f, 1.0f);
    return std::acos(cs) * (180.0f / 3.14159265358979323846f);
}

std::vector<Pt2> smooth_contour_laplacian_locked(
    std::vector<Pt2> pts, float lock_angle_deg, int iters, float lambda
) {
    const size_t n = pts.size();
    if (n < 3) return pts;
    std::vector<uint8_t> locked(n, 0);
    for (size_t i = 0; i < n; ++i) {
        if (turning_angle_deg(pts[(i + n - 1) % n], pts[i], pts[(i + 1) % n]) >= lock_angle_deg) {
            locked[i] = 1;
        }
    }
    std::vector<Pt2> next(n);
    for (int it = 0; it < iters; ++it) {
        for (size_t i = 0; i < n; ++i) {
            if (locked[i]) {
                next[i] = pts[i];
                continue;
            }
            Pt2 prev = pts[(i + n - 1) % n];
            Pt2 cur = pts[i];
            Pt2 nxt = pts[(i + 1) % n];
            float mx = (prev.x + nxt.x) * 0.5f;
            float my = (prev.y + nxt.y) * 0.5f;
            next[i] = {cur.x + lambda * (mx - cur.x), cur.y + lambda * (my - cur.y)};
        }
        pts.swap(next);
    }
    return pts;
}

inline bool point_in_polygon(float x, float y, const std::vector<Pt2>& poly) {
    const size_t n = poly.size();
    bool inside = false;
    size_t j = n - 1;
    for (size_t i = 0; i < n; ++i) {
        float xi = poly[i].x, yi = poly[i].y;
        float xj = poly[j].x, yj = poly[j].y;
        if (((yi > y) != (yj > y)) &&
            (x < (xj - xi) * (y - yi) / (yj - yi + std::numeric_limits<float>::epsilon()) + xi)) {
            inside = !inside;
        }
        j = i;
    }
    return inside;
}

// Fast exact scanline 4x4 polygon coverage rasterizer (identical result to point_in_polygon grid, 20x faster!)
void rasterize_polygon_coverage(
    const std::vector<Pt2>& poly, int w, int h, int samples, bool subtract, std::vector<float>& coverage
) {
    const size_t n = poly.size();
    if (n < 3) return;
    float min_xf = std::numeric_limits<float>::max(), max_xf = -std::numeric_limits<float>::max();
    float min_yf = std::numeric_limits<float>::max(), max_yf = -std::numeric_limits<float>::max();
    for (const auto& p : poly) {
        if (p.x < min_xf) min_xf = p.x;
        if (p.x > max_xf) max_xf = p.x;
        if (p.y < min_yf) min_yf = p.y;
        if (p.y > max_yf) max_yf = p.y;
    }
    int x0 = std::max(0, static_cast<int>(std::floor(min_xf)) - 1);
    int y0 = std::max(0, static_cast<int>(std::floor(min_yf)) - 1);
    int x1 = std::min(w - 1, static_cast<int>(std::ceil(max_xf)) + 1);
    int y1 = std::min(h - 1, static_cast<int>(std::ceil(max_yf)) + 1);
    if (x0 > x1 || y0 > y1) return;

    const float inv = 1.0f / float(samples);
    const float inv2 = 1.0f / float(samples * samples);
    const int bw = x1 - x0 + 1;
    std::vector<uint8_t> row_hits(bw);
    std::vector<float> xs_cross;
    xs_cross.reserve(64);

    for (int y = y0; y <= y1; ++y) {
        std::fill(row_hits.begin(), row_hits.end(), 0);
        for (int sy = 0; sy < samples; ++sy) {
            float py = float(y) + (float(sy) + 0.5f) * inv;
            xs_cross.clear();
            size_t j = n - 1;
            for (size_t i = 0; i < n; ++i) {
                float yi = poly[i].y, yj = poly[j].y;
                if ((yi > py) != (yj > py)) {
                    float xi = poly[i].x, xj = poly[j].x;
                    float xint = (xj - xi) * (py - yi) / (yj - yi + std::numeric_limits<float>::epsilon()) + xi;
                    xs_cross.push_back(xint);
                }
                j = i;
            }
            if (xs_cross.size() < 2) continue;
            std::sort(xs_cross.begin(), xs_cross.end());
            for (size_t k = 0; k + 1 < xs_cross.size(); k += 2) {
                float xa = xs_cross[k];
                float xb = xs_cross[k + 1];
                int px_start = std::max(x0, static_cast<int>(std::floor(xa)));
                int px_end   = std::min(x1, static_cast<int>(std::floor(xb)));
                for (int px = px_start; px <= px_end; ++px) {
                    int cnt = 0;
                    for (int sx = 0; sx < samples; ++sx) {
                        float sample_x = float(px) + (float(sx) + 0.5f) * inv;
                        if (sample_x >= xa && sample_x < xb) ++cnt;
                    }
                    row_hits[px - x0] = static_cast<uint8_t>(row_hits[px - x0] + cnt);
                }
            }
        }
        for (int x = x0; x <= x1; ++x) {
            uint8_t hcnt = row_hits[x - x0];
            if (hcnt == 0) continue;
            float cov = float(hcnt) * inv2;
            size_t idx = size_t(y) * w + x;
            if (subtract) {
                coverage[idx] = std::clamp(coverage[idx] - cov, 0.0f, 1.0f);
            } else if (cov > coverage[idx]) {
                coverage[idx] = cov;
            }
        }
    }
}

bool is_opaque_ink_core(const uint8_t* p) {
    if (p[3] < 200 || is_white_rgb(p)) return false;
    if (p[3] == 255) {
        return channel_max(p) <= 12 && pixel_chroma(p) <= 12;
    }
    return pixel_luma(p) <= 48 && pixel_chroma(p) <= 24;
}

bool is_true_solid_core(const uint8_t* p, bool occupancy) {
    if (p[3] < 255 || is_white_rgb(p)) return false;
    if (occupancy) return true;
    return channel_max(p) <= 12 && pixel_chroma(p) <= 12;
}

bool is_outline_aa_fringe(const uint8_t* p, bool occupancy) {
    if (p[3] == 0 || p[3] == 255 || is_white_rgb(p)) return false;
    return occupancy ? true : is_ink_black(p, 1);
}

std::vector<uint32_t> dist_sq_to_solid_core(const std::vector<uint8_t>& mask, int w, int h) {
    constexpr uint32_t INF = std::numeric_limits<uint32_t>::max() / 4;
    constexpr int RADIUS = 4;
    std::vector<uint32_t> dist(mask.size(), INF);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (mask[idx]) {
                dist[idx] = 0;
                continue;
            }
            uint32_t best = INF;
            int y0 = std::max(0, y - RADIUS), y1 = std::min(h - 1, y + RADIUS);
            int x0 = std::max(0, x - RADIUS), x1 = std::min(w - 1, x + RADIUS);
            for (int ny = y0; ny <= y1; ++ny) {
                int dy = ny - y;
                for (int nx = x0; nx <= x1; ++nx) {
                    if (mask[size_t(ny) * w + nx]) {
                        int dx = nx - x;
                        uint32_t d = uint32_t(dx * dx + dy * dy);
                        if (d < best) best = d;
                    }
                }
            }
            dist[idx] = best;
        }
    }
    return dist;
}

void enforce_outline_aa_falloff(uint8_t* img, int w, int h, bool occupancy) {
    constexpr uint8_t MAX_AA_ALPHA = 230;
    constexpr float FALLOFF = 0.68f;
    constexpr uint32_t INF = std::numeric_limits<uint32_t>::max() / 4;
    if (w < 3 || h < 3) return;

    const size_t len = size_t(w) * size_t(h);
    std::vector<uint8_t> mask(len, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (is_true_solid_core(img + idx * 4, occupancy)) mask[idx] = 1;
        }
    }
    auto dist = dist_sq_to_solid_core(mask, w, h);

    struct FringePx {
        uint32_t d;
        int x, y;
        size_t idx;
    };
    std::vector<FringePx> fringe;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            const uint8_t* p = img + idx * 4;
            if (!is_outline_aa_fringe(p, occupancy)) continue;
            if (!ink_pixel_faces_outside(img, w, h, x, y)) continue;
            if (dist[idx] == 0 || dist[idx] >= INF) continue;
            fringe.push_back({dist[idx], x, y, idx});
        }
    }

    auto put_fringe = [&](size_t idx, uint8_t a) {
        uint8_t* p = img + idx * 4;
        if (!occupancy) {
            p[0] = 0; p[1] = 0; p[2] = 0;
        }
        p[3] = a;
    };

    // Outside-in
    std::sort(fringe.begin(), fringe.end(), [](const FringePx& a, const FringePx& b) {
        return (a.d != b.d) ? (a.d > b.d) : (a.idx < b.idx);
    });
    for (const auto& f : fringe) {
        uint8_t a = img[f.idx * 4 + 3];
        for (int dy = -1; dy <= 1; ++dy) {
            int ny = f.y + dy;
            if (ny < 0 || ny >= h) continue;
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                int nx = f.x + dx;
                if (nx < 0 || nx >= w) continue;
                size_t nidx = size_t(ny) * w + nx;
                if (dist[nidx] <= f.d) continue;
                const uint8_t* q = img + nidx * 4;
                if (is_outline_aa_fringe(q, occupancy)) {
                    if (q[3] > a) a = q[3];
                }
            }
        }
        if (a > MAX_AA_ALPHA) a = MAX_AA_ALPHA;
        if (a != img[f.idx * 4 + 3]) put_fringe(f.idx, a);
    }

    // Inside-out
    std::sort(fringe.begin(), fringe.end(), [](const FringePx& a, const FringePx& b) {
        return (a.d != b.d) ? (a.d < b.d) : (a.idx < b.idx);
    });
    for (const auto& f : fringe) {
        uint8_t cap = 255;
        bool has_inner = false;
        for (int dy = -1; dy <= 1; ++dy) {
            int ny = f.y + dy;
            if (ny < 0 || ny >= h) continue;
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                int nx = f.x + dx;
                if (nx < 0 || nx >= w) continue;
                size_t nidx = size_t(ny) * w + nx;
                if (dist[nidx] >= f.d || mask[nidx]) continue;
                const uint8_t* q = img + nidx * 4;
                if (is_outline_aa_fringe(q, occupancy)) {
                    has_inner = true;
                    uint8_t inner_cap = clamp_u8_round(float(q[3]) * FALLOFF);
                    if (inner_cap < cap) cap = inner_cap;
                }
            }
        }
        if (!has_inner) continue;
        uint8_t cur = img[f.idx * 4 + 3];
        uint8_t a = std::max<uint8_t>(1, std::min(cur, cap));
        if (a != cur) put_fringe(f.idx, a);
    }
}

void refine_outline_boundary_aa(uint8_t* img, int w, int h, bool occupancy) {
    constexpr uint8_t MAX_AA_ALPHA = 230;
    constexpr uint32_t MAX_CORE_DIST_SQ = 8;
    constexpr uint32_t DEEP_CONCAVE = 5;
    constexpr float GAMMA = 0.38f;
    if (w < 3 || h < 3) return;

    const size_t len = size_t(w) * size_t(h);
    std::vector<uint8_t> src(img, img + len * 4);
    std::vector<uint8_t> mask(len, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            if (is_true_solid_core(src.data() + idx * 4, occupancy)) mask[idx] = 1;
        }
    }
    auto dist = dist_sq_to_solid_core(mask, w, h);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            const uint8_t* p = src.data() + idx * 4;
            if (p[3] == 0 || p[3] >= MAX_AA_ALPHA) continue;
            if (is_white_rgb(p)) continue;
            if (!occupancy && !is_ink_black(p, 1)) continue;
            if (!ink_pixel_faces_outside(src.data(), w, h, x, y)) continue;
            if (dist[idx] == 0 || dist[idx] > MAX_CORE_DIST_SQ) continue;

            uint32_t nbs = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = x + dx;
                    if (nx < 0 || nx >= w) continue;
                    if (mask[size_t(ny) * w + nx]) ++nbs;
                }
            }
            if (nbs >= DEEP_CONCAVE) continue;

            float t = float(p[3]) / 255.0f;
            uint8_t lifted = clamp_u8_round(std::pow(t, GAMMA) * 255.0f);
            uint8_t a = std::min(MAX_AA_ALPHA, std::max(lifted, p[3]));
            if (a == p[3]) continue;
            uint8_t* dst = img + idx * 4;
            if (!occupancy) {
                dst[0] = 0; dst[1] = 0; dst[2] = 0;
            }
            dst[3] = a;
        }
    }
    enforce_outline_aa_falloff(img, w, h, occupancy);
}

void close_nearly_opaque_ink_cores(uint8_t* img, int w, int h) {
    const size_t len = size_t(w) * size_t(h);
    for (size_t i = 0; i < len; ++i) {
        uint8_t* p = img + i * 4;
        if (!is_opaque_ink_core(p)) continue;
        p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 255;
    }
}

void clear_soft_ink_haze(uint8_t* img, int w, int h, uint8_t hard_alpha) {
    const size_t len = size_t(w) * size_t(h);
    std::vector<uint8_t> src(img, img + len * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            const uint8_t* p = src.data() + idx * 4;
            if (is_white_rgb(p)) continue;
            if (is_ink_black(p, 1) && p[3] < hard_alpha && ink_pixel_faces_outside(src.data(), w, h, x, y)) {
                uint8_t* dst = img + idx * 4;
                dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 0;
            }
        }
    }
}

void smooth_ink_contour_impl(uint8_t* img, int w, int h, bool occupancy) {
    constexpr uint8_t HARD_ALPHA = 128;
    constexpr size_t MIN_CONTOUR = 8;
    constexpr float LOCK_ANGLE_DEG = 55.0f;
    constexpr int LAPLACE_ITERS = 2;
    constexpr float LAPLACE_LAMBDA = 0.35f;
    constexpr int SUBSAMPLES = 4;
    constexpr float DROP_COVERAGE = 0.04f;

    if (w < 3 || h < 3) return;
    const size_t len = size_t(w) * size_t(h);

    std::vector<uint8_t> mask(len, 0);
    for (size_t i = 0; i < len; ++i) {
        const uint8_t* p = img + i * 4;
        bool hard = occupancy ? (p[3] >= HARD_ALPHA) : is_ink_black(p, HARD_ALPHA);
        if (hard) mask[i] = 1;
    }

    auto contours = extract_ink_contours(mask, w, h, MIN_CONTOUR);
    auto holes = extract_secondary_holes(img, mask, w, h, MIN_CONTOUR);

    if (contours.empty() && holes.empty()) {
        clear_soft_ink_haze(img, w, h, HARD_ALPHA);
        if (!occupancy) close_nearly_opaque_ink_cores(img, w, h);
        refine_outline_boundary_aa(img, w, h, occupancy);
        return;
    }

    std::vector<float> coverage(len, 0.0f);
    for (auto& c : contours) {
        auto sm = smooth_contour_laplacian_locked(std::move(c), LOCK_ANGLE_DEG, LAPLACE_ITERS, LAPLACE_LAMBDA);
        rasterize_polygon_coverage(sm, w, h, SUBSAMPLES, false, coverage);
    }
    for (auto& c : holes) {
        auto sm = smooth_contour_laplacian_locked(std::move(c), LOCK_ANGLE_DEG, LAPLACE_ITERS, LAPLACE_LAMBDA);
        rasterize_polygon_coverage(sm, w, h, SUBSAMPLES, true, coverage);
    }

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t idx = size_t(y) * w + x;
            uint8_t* p = img + idx * 4;
            bool hard = mask[idx] != 0;
            bool soft = (p[3] > 0 && p[3] < HARD_ALPHA) && (occupancy || is_ink_black(p, 1));
            bool skip_fill = !occupancy && p[3] > 0 && !is_ink_black(p, 1);

            if (skip_fill || p[3] == 0 || is_white_rgb(p)) continue;
            if (hard && !is_mask_boundary(mask, w, h, x, y)) continue;

            float cov = coverage[idx];
            if (cov <= DROP_COVERAGE) {
                if (soft) p[3] = 0;
                continue;
            }
            uint8_t a_cov = clamp_u8_round(cov * 255.0f);
            uint8_t a = std::min(a_cov, p[3]);
            if (a != p[3]) p[3] = a;
        }
    }

    if (!occupancy) close_nearly_opaque_ink_cores(img, w, h);
    refine_outline_boundary_aa(img, w, h, occupancy);
}

} // namespace

extern "C" {

__declspec(dllexport) void tm2_bleed_transparent_rgb(uint8_t* rgba, int w, int h, int max_passes) {
    bleed_transparent_rgb_impl(rgba, w, h, max_passes);
}

__declspec(dllexport) void tm2_finish_sprite(uint8_t* rgba, int w, int h, int is_icon, int is_extra_frame) {
    if (!rgba || w <= 0 || h <= 0) return;
    clear_orthogonally_isolated_impl(rgba, w, h);
    sharpen_ai_upscaled_impl(rgba, w, h, is_icon ? 0.4f : 1.0f);
    if (is_icon) {
        smooth_ink_contour_impl(rgba, w, h, is_extra_frame != 0);
    }
}

}
