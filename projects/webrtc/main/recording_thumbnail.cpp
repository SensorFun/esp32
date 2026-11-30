#include "recording_thumbnail.h"
#include "motion_detector.h"
#include "motion_jpeg.h"
#include "esp_heap_caps.h"
#include "img_converters.h"
#include <algorithm>
#include <cstring>
#include <memory>

namespace motion {
namespace {

constexpr int kWidth = 160, kHeight = 120;
struct Workspace {
    JpegWorkspace jpeg;
    uint8_t pixels[kWidth * kHeight];
};
struct Decode {
    const uint8_t *jpeg;
    size_t remaining;
    uint8_t *pixels;
    int width = 0, height = 0, stride = 0, step = 1;
};

size_t input(JDEC *decoder, uint8_t *buffer, size_t count) {
    auto &source = *static_cast<Decode *>(decoder->device);
    count = std::min(count, source.remaining);
    if (buffer) memcpy(buffer, source.jpeg, count);
    source.jpeg += count;
    source.remaining -= count;
    return count;
}

int output(JDEC *decoder, void *pixels, JRECT *rect) {
    const auto &target = *static_cast<Decode *>(decoder->device);
    const auto *source = static_cast<const uint8_t *>(pixels);
    const int source_stride = rect->right - rect->left + 1;
    const int right = std::min<int>(rect->right, target.width - 1);
    const int bottom = std::min<int>(rect->bottom, target.height - 1);
    const int step = target.step;
    const int left = (rect->left + step - 1) / step * step;
    const int top = (rect->top + step - 1) / step * step;
    for (int y = top; y <= bottom; y += step) {
        const auto *row = source + (y - rect->top) * source_stride;
        auto *destination = target.pixels + y / step * target.stride;
        for (int x = left; x <= right; x += step) destination[x / step] = row[x - rect->left];
    }
    return 1;
}

struct Encode { uint8_t *out; size_t length = 0; };
size_t write_jpeg(void *context, size_t offset, const void *data, size_t length) {
    auto &target = *static_cast<Encode *>(context);
    if (offset <= kThumbnailBytes && length <= kThumbnailBytes - offset && length) {
        memcpy(target.out + offset, data, length);
    }
    target.length = offset + length;
    return length;
}

}  // namespace

size_t make_thumbnail(const uint8_t *jpeg, size_t length, uint8_t *out) {
    if (!length) return 0;
    std::unique_ptr<Workspace, decltype(&heap_caps_free)> workspace(
        static_cast<Workspace *>(heap_caps_malloc(sizeof(Workspace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        heap_caps_free);
    if (!workspace) return 0;
    Decode source{jpeg, length, workspace->pixels};
    JDEC decoder{};
    if (jd_prepare(&decoder, input, workspace->jpeg.bytes, sizeof(workspace->jpeg.bytes), &source) != JDR_OK ||
        decoder.width > 4096 || decoder.height > 4096) return 0;
    uint8_t scale = 0;
    while (scale < 3 && ((decoder.width >> scale) > kWidth || (decoder.height >> scale) > kHeight)) ++scale;
    source.width = decoder.width >> scale;
    source.height = decoder.height >> scale;
    if (!source.width || !source.height) return 0;
    source.step = std::max((source.width + kWidth - 1) / kWidth, (source.height + kHeight - 1) / kHeight);
    source.stride = (source.width + source.step - 1) / source.step;
    const int height = (source.height + source.step - 1) / source.step;
    if (jd_decomp(&decoder, output, scale) != JDR_OK) return 0;
    for (const uint8_t quality : {48, 32, 20, 10}) {
        Encode target{out};
        if (fmt2jpg_cb(source.pixels, source.stride * height, source.stride, height, PIXFORMAT_GRAYSCALE,
                       quality, write_jpeg, &target) && target.length && target.length <= kThumbnailBytes)
            return target.length;
    }
    return 0;
}

}  // namespace motion
