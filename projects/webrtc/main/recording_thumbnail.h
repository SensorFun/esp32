#pragma once

#include <cstddef>
#include <cstdint>

namespace motion {

constexpr size_t kThumbnailBytes = 4096;

// Downscale a camera JPEG and encode a bounded, grayscale preview.
size_t make_thumbnail(const uint8_t *jpeg, size_t length, uint8_t *out);

}  // namespace motion
