#include "optical_flow.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace motion {
namespace {

// Source span [first, end) that output index i averages along one axis.
inline int span_first(int i, int source, int output) { return i * source / output; }
inline int span_end(int i, int source, int output) {
    return std::max(span_first(i, source, output) + 1, (i + 1) * source / output);
}

inline uint8_t luma(const uint8_t *p) { return uint8_t((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8); }

// Separable box blur in place; one line of scratch per pass.
void box_blur(uint8_t *image, int width, int height, int radius, Cooperate cooperate) {
    if (radius <= 0) return;
    const int taps = 2 * radius + 1;
    uint8_t line[GrayScaler::kMaxSource];
    for (int y = 0; y < height; ++y) {
        if (cooperate && y % 16 == 0) cooperate();
        uint8_t *row = image + y * width;
        std::memcpy(line, row, width);
        for (int x = 0; x < width; ++x) {
            int sum = 0;
            for (int k = -radius; k <= radius; ++k) sum += line[std::clamp(x + k, 0, width - 1)];
            row[x] = uint8_t((sum + taps / 2) / taps);
        }
    }
    for (int x = 0; x < width; ++x) {
        if (cooperate && x % 32 == 0) cooperate();
        for (int y = 0; y < height; ++y) line[y] = image[y * width + x];
        for (int y = 0; y < height; ++y) {
            int sum = 0;
            for (int k = -radius; k <= radius; ++k) sum += line[std::clamp(y + k, 0, height - 1)];
            image[y * width + x] = uint8_t((sum + taps / 2) / taps);
        }
    }
}

struct Image { const uint8_t *p; int w, h; };

inline float at(const Image &image, int x, int y) {
    return image.p[std::clamp(y, 0, image.h - 1) * image.w + std::clamp(x, 0, image.w - 1)];
}

float bilinear(const Image &image, float x, float y) {
    const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
    const float fx = x - x0, fy = y - y0;
    const float top = at(image, x0, y0) * (1 - fx) + at(image, x0 + 1, y0) * fx;
    const float bottom = at(image, x0, y0 + 1) * (1 - fx) + at(image, x0 + 1, y0 + 1) * fx;
    return top * (1 - fy) + bottom * fy;
}

float mean(const Image &image) {
    const int pixels = image.w * image.h;
    uint32_t sum = 0;
    for (int i = 0; i < pixels; ++i) sum += image.p[i];
    return float(sum) / pixels;
}

struct Track { float u, v; bool textured; };

// Symmetric optical flow for one window: gradients average both frames, so an
// object entering a flat background is still trackable. dmean removes global
// brightness changes such as auto exposure steps.
Track track(const Image &prev, const Image &cur, int x0, int y0, int x1, int y1,
            float u, float v, float dmean, float min_texture, float max_flow) {
    float gxx = 0, gxy = 0, gyy = 0;
    int n = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float gx = 0.25f * (at(prev, x + 1, y) - at(prev, x - 1, y) + at(cur, x + 1, y) - at(cur, x - 1, y));
            const float gy = 0.25f * (at(prev, x, y + 1) - at(prev, x, y - 1) + at(cur, x, y + 1) - at(cur, x, y - 1));
            gxx += gx * gx; gxy += gx * gy; gyy += gy * gy; ++n;
        }
    }
    const float det = gxx * gyy - gxy * gxy;
    const float trace = gxx + gyy;
    const float eigen = 0.5f * (trace - std::sqrt(std::max(0.0f, trace * trace - 4 * det))) / std::max(n, 1);
    if (n == 0 || eigen < min_texture || det <= 1e-6f) return {u, v, false};
    for (int iteration = 0; iteration < 4; ++iteration) {
        float bx = 0, by = 0;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const float gx = 0.25f * (at(prev, x + 1, y) - at(prev, x - 1, y) + at(cur, x + 1, y) - at(cur, x - 1, y));
                const float gy = 0.25f * (at(prev, x, y + 1) - at(prev, x, y - 1) + at(cur, x, y + 1) - at(cur, x, y - 1));
                const float error = bilinear(cur, x + u, y + v) - at(prev, x, y) - dmean;
                bx += gx * error; by += gy * error;
            }
        }
        const float du = -(gyy * bx - gxy * by) / det;
        const float dv = -(gxx * by - gxy * bx) / det;
        u = std::clamp(u + du, -max_flow, max_flow);
        v = std::clamp(v + dv, -max_flow, max_flow);
        if (du * du + dv * dv < 1e-4f) break;
    }
    return {u, v, true};
}

}  // namespace

void analysis_size(int width, int height, int &out_width, int &out_height) {
    out_width = std::max(1, width >> kAnalysisScale);
    out_height = std::max(1, height >> kAnalysisScale);
}

void rgb888_to_gray(const uint8_t *rgb, int width, int height, uint8_t *gray, int out_width, int out_height,
                    Cooperate cooperate) {
    for (int y = 0; y < out_height; ++y) {
        if (cooperate && y % 8 == 0) cooperate();
        const int sy0 = span_first(y, height, out_height), sy1 = span_end(y, height, out_height);
        for (int x = 0; x < out_width; ++x) {
            const int sx0 = span_first(x, width, out_width), sx1 = span_end(x, width, out_width);
            uint32_t sum = 0;
            for (int sy = sy0; sy < sy1; ++sy)
                for (int sx = sx0; sx < sx1; ++sx) sum += luma(rgb + (size_t(sy) * width + sx) * 3);
            gray[y * out_width + x] = uint8_t(sum / uint32_t((sx1 - sx0) * (sy1 - sy0)));
        }
    }
}

bool GrayScaler::begin(int width, int height, int out_width, int out_height, uint8_t *gray) {
    ok_ = width > 0 && height > 0 && width <= kMaxSource && height <= kMaxSource && gray &&
          out_width > 0 && out_height > 0 && out_width <= kMaxSource && out_width * out_height <= kMaxPixels;
    if (!ok_) return false;
    width_ = width; height_ = height; out_width_ = out_width; out_height_ = out_height; gray_ = gray; next_row_ = 0;
    std::memset(sums_, 0, sizeof(sums_));
    // Output columns that each source column contributes to (one, or two when upscaling).
    for (int sx = 0; sx < width; ++sx) { first_x_[sx] = UINT16_MAX; last_x_[sx] = 0; }
    for (int x = 0; x < out_width; ++x)
        for (int sx = span_first(x, width, out_width); sx < span_end(x, width, out_width); ++sx) {
            first_x_[sx] = uint16_t(std::min<int>(first_x_[sx], x));
            last_x_[sx] = uint16_t(std::max<int>(last_x_[sx], x));
        }
    return true;
}

bool GrayScaler::add(const uint8_t *pixels, int left, int top, int right, int bottom, int stride, int channels) {
    if (!ok_ || left < 0 || top < 0 || right >= width_ || bottom >= height_ || left > right || top > bottom ||
        (channels != 1 && channels != 3)) return ok_ = false;
    const int columns = stride > 0 ? stride : right - left + 1;
    if (columns < right - left + 1) return ok_ = false;
    for (int sy = top; sy <= bottom; ++sy) {
        // Output rows whose span contains source row sy.
        int y = std::max(next_row_, span_first(sy, out_height_, height_) - 1);
        while (y < out_height_ && span_first(y, height_, out_height_) <= sy) {
            if (sy < span_end(y, height_, out_height_)) {
                if (y >= next_row_ + kRing) return ok_ = false;
                uint16_t *sums = sums_[y % kRing];
                const uint8_t *p = pixels + size_t(sy - top) * columns * channels;
                for (int sx = left; sx <= right; ++sx, p += channels) {
                    const uint8_t value = channels == 1 ? *p : luma(p);
                    for (int x = first_x_[sx]; x <= last_x_[sx]; ++x) sums[x] += value;
                }
            }
            ++y;
        }
    }
    // A block ending at the right edge completes every source row up to bottom.
    if (right == width_ - 1) close_rows(bottom);
    return ok_;
}

void GrayScaler::close_rows(int last_source_row) {
    while (next_row_ < out_height_ && span_end(next_row_, height_, out_height_) - 1 <= last_source_row) {
        const int y = next_row_;
        const int rows = span_end(y, height_, out_height_) - span_first(y, height_, out_height_);
        uint16_t *sums = sums_[y % kRing];
        for (int x = 0; x < out_width_; ++x) {
            const int count = rows * (span_end(x, width_, out_width_) - span_first(x, width_, out_width_));
            gray_[y * out_width_ + x] = uint8_t(sums[x] / count);
            sums[x] = 0;
        }
        ++next_row_;
    }
}

Grid grid_size(int width, int height, int columns) {
    int cols = std::max(1, columns);
    while (cols > 1 && width / cols < kMinCellPixels) cols /= 2;
    // Square-ish cells: rows follow the picture's shape, each at least kMinCellPixels tall.
    int rows = std::max(1, int(std::lround(double(cols) * height / std::max(width, 1))));
    rows = std::max(1, std::min(rows, height / kMinCellPixels));
    return {cols, rows, cols < columns};
}

FlowParams scaled_params(int width, int height, int columns, float speed_percent, int smoothing,
                         float min_texture, float min_area, float interval) {
    FlowParams params;
    params.columns = columns;
    const Grid grid = grid_size(width, height, columns);
    const float cell = float(width) / grid.cols;
    // Single-level flow cannot follow a shift much larger than its window;
    // allow at least the previous fixed 8 px, more for larger cells.
    params.max_flow = std::max(8.0f, cell);
    // Minimum speed is per second, but sensor noise is per frame: at 10
    // analysed frames per second, 4 px/s would be 0.4 px per frame, and on a
    // still 160x120 ESP32-CAM picture that marked 3% of cells as moving.
    const float flow = speed_percent / 100.0f * width * interval;
    params.min_flow = std::min(std::max(flow, kNoiseFlow), 0.75f * params.max_flow);
    params.blur = smoothing <= 0 ? 0 : std::clamp(int(std::lround(cell * 0.1f * smoothing)), 1, kMaxBlur);
    params.min_texture = min_texture;
    params.min_area = min_area;
    return params;
}

OpticalFlow::OpticalFlow() : own_(size_t(kMaxPixels) * 2), prev_(own_.data()), cur_(own_.data() + kMaxPixels) {}

bool OpticalFlow::process(const uint8_t *gray, int width, int height, const FlowParams &params, FlowResult &result,
                          Cooperate cooperate) {
    if (width > 0 && height > 0 && width * height <= kMaxPixels) std::memcpy(cur_, gray, size_t(width) * height);
    return process(width, height, params, result, cooperate);
}

bool OpticalFlow::process(int width, int height, const FlowParams &params, FlowResult &result, Cooperate cooperate) {
    result.motion = false; result.area = 0; result.mean_flow = 0;
    if (width <= 0 || height <= 0 || width > GrayScaler::kMaxSource || height > GrayScaler::kMaxSource ||
        width * height > kMaxPixels) {
        result.cols = result.rows = 0; result.moving.fill(0); primed_ = false;
        return false;
    }
    box_blur(cur_, width, height, std::clamp(params.blur, 0, kMaxBlur), cooperate);
    // The grid's cells tile the whole frame, whatever its size.
    const Grid grid = grid_size(width, height, params.columns);
    result.cols = grid.cols; result.rows = grid.rows;
    result.moving.fill(0);
    if (!primed_ || width != width_ || height != height_) {
        width_ = width; height_ = height;
        std::swap(prev_, cur_);
        primed_ = true;
        return false;
    }
    const Image prev{prev_, width, height}, cur{cur_, width, height};
    const float dmean = mean(cur) - mean(prev);
    int moving = 0;
    float flow_sum = 0;
    for (int row = 0; row < result.rows; ++row) {
        if (cooperate) cooperate();
        const int y0 = row * height / result.rows, y1 = (row + 1) * height / result.rows;
        for (int col = 0; col < result.cols; ++col) {
            const int x0 = col * width / result.cols, x1 = (col + 1) * width / result.cols;
            // One level is enough: detection only needs flow above min_flow,
            // and large motions still exceed it when underestimated.
            Track fine = track(prev, cur, x0, y0, x1, y1, 0, 0, dmean, params.min_texture, params.max_flow);
            if (!fine.textured) continue;
            const float magnitude = std::sqrt(fine.u * fine.u + fine.v * fine.v);
            if (magnitude >= params.min_flow) {
                result.moving[size_t(row) * result.cols + col] = 1;
                ++moving; flow_sum += magnitude;
            }
        }
    }
    result.area = 100.0f * moving / (result.cols * result.rows);
    result.mean_flow = moving ? flow_sum / moving : 0;
    result.motion = moving > 0 && result.area >= params.min_area;
    std::swap(prev_, cur_);
    return true;
}

}  // namespace motion
