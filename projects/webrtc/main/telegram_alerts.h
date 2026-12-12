#pragma once

#include <cstddef>
#include <cstdint>

namespace telegram_alerts {

void start();
bool usb_command(const char *command);
bool configured();
// Nonzero while an alert can be queued. The value identifies the current credentials.
uint32_t destination();
// Copies the caller's JPEG into PSRAM when there is room in the upload queue.
bool queue_jpeg(uint32_t destination, const uint8_t *jpeg, size_t length);

}  // namespace telegram_alerts
