#include "telegram_alerts.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string_view>

#include "camera_access.h"
#include "common/telegram.h"
#include "diagnostics.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "motion.h"
#include "nvs.h"
#include "provisioning.h"

namespace telegram_alerts {
namespace {

constexpr char nvs_namespace[] = "telegram";
constexpr char nvs_key[] = "destination";
struct GroupSettings {
    int64_t chat_id = 0;
    char token[129]{};
};
struct Destination {
    GroupSettings group;
    int32_t thread_id = 0;
};
static_assert(sizeof(Destination) > sizeof(GroupSettings));
struct Image {
    uint32_t version;
    uint8_t *jpeg;
    size_t length;
    time_t captured_at;
};
enum class State { disabled, searching, creating_topic, topic_error, ready };
std::atomic<State> state{State::disabled};
std::atomic<uint32_t> version{1};
std::atomic<bool> initialized{false};
Destination settings;
SemaphoreHandle_t lock;
QueueHandle_t images;
TaskHandle_t task;

struct Guard {
    Guard() { xSemaphoreTake(lock, portMAX_DELAY); }
    ~Guard() { xSemaphoreGive(lock); }
};

bool valid_token(std::string_view token) {
    const auto colon = token.find(':');
    return token.size() < sizeof(GroupSettings::token) && colon != token.npos && colon != 0 &&
        colon + 1 < token.size() &&
        token.substr(0, colon).find_first_not_of("0123456789") == token.npos &&
        token.substr(colon + 1).find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == token.npos;
}

esp_err_t store(const Destination &value) {
    nvs_handle_t handle;
    esp_err_t error = nvs_open(nvs_namespace, NVS_READWRITE, &handle);
    if (error != ESP_OK) return error;
    if (value.group.token[0]) error = nvs_set_blob(handle, nvs_key, &value, sizeof(value));
    else {
        error = nvs_erase_key(handle, nvs_key);
        if (error == ESP_ERR_NVS_NOT_FOUND) error = ESP_OK;
    }
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error;
}

void load() {
    nvs_handle_t handle;
    if (nvs_open(nvs_namespace, NVS_READONLY, &handle) != ESP_OK) return;
    Destination saved{};
    size_t length = sizeof(saved);
    const auto error = nvs_get_blob(handle, nvs_key, &saved, &length);
    nvs_close(handle);
    // Earlier firmware saved only GroupSettings. Its topic ID stays zero.
    const auto &group = saved.group;
    if (error == ESP_OK && (length == sizeof(saved) || length == sizeof(GroupSettings)) &&
        group.token[128] == '\0' && valid_token(group.token) && group.chat_id <= 0 &&
        group.chat_id > -(int64_t{1} << 52) && saved.thread_id >= 0 &&
        (group.chat_id || !saved.thread_id)) {
        settings = saved;
    }
}

State setup_state(const Destination &value) {
    if (!value.group.token[0]) return State::disabled;
    if (!value.group.chat_id) return State::searching;
    return value.thread_id ? State::ready : State::creating_topic;
}

bool save_group(Destination current, uint32_t current_version, int64_t group) {
    Guard guard;
    if (version != current_version || group >= 0 || group == current.group.chat_id) return false;
    current.group.chat_id = group;
    current.thread_id = 0;
    if (store(current) != ESP_OK) {
        diagnostic_event("warning", "Could not save the Telegram group");
        return false;
    }
    settings = current;
    state = State::creating_topic;
    return true;
}

void wait_to_retry(const common::TelegramResult &result) {
    const int retry_ms = std::max(15000, std::min(result.retry_after_seconds, 3600) * 1000);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(retry_ms));
}

void worker(void *) {
    for (;;) {
        Destination current;
        uint32_t current_version;
        State current_state;
        {
            Guard guard;
            current = settings;
            current_version = version;
            current_state = state;
        }
        if (!current.group.token[0]) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!provisioning_is_ready() || time(nullptr) <= 1700000000) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }

        const common::Telegram telegram(current.group.token, current.group.chat_id);
        if (!current.group.chat_id) {
            int64_t group = 0;
            const auto result = telegram.discover_group(group);
            if (result && group && save_group(current, current_version, group)) continue;
            if (!result) {
                diagnostic_eventf("warning", "Telegram group lookup failed (HTTP %d, error %s)",
                                  result.http_status, esp_err_to_name(result.error));
            }
            wait_to_retry(result);
            continue;
        }

        if (!current.thread_id) {
            char camera_id[13]{};
            common::TelegramResult result{camera_access::mac_room(camera_id, sizeof(camera_id))};
            if (result) result = telegram.create_topic(camera_id, current.thread_id);
            if (result.migrate_to_chat_id &&
                save_group(current, current_version, result.migrate_to_chat_id)) continue;
            {
                Guard guard;
                if (version != current_version) continue;
                if (result) {
                    // Keep the returned ID while committing. A failed NVS write
                    // should retry the write without creating another topic.
                    settings.thread_id = current.thread_id;
                    state = State::creating_topic;
                    continue;
                }
                state = State::topic_error;
            }
            diagnostic_eventf("warning", "Telegram topic creation failed (HTTP %d, error %s)",
                              result.http_status, esp_err_to_name(result.error));
            wait_to_retry(result);
            continue;
        }

        if (current_state != State::ready) {
            {
                Guard guard;
                if (version != current_version) continue;
                if (store(current) == ESP_OK) {
                    state = State::ready;
                    diagnostic_event("info", "Telegram camera topic linked");
                    continue;
                }
            }
            diagnostic_event("warning", "Could not save the Telegram topic");
            wait_to_retry({});
            continue;
        }

        Image image;
        if (xQueueReceive(images, &image, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
        std::unique_ptr<uint8_t, decltype(&heap_caps_free)> jpeg(image.jpeg, heap_caps_free);
        const auto motion = motion_settings();
        if (image.version != current_version || image.version != destination() ||
            !motion.enabled || !motion.notify_telegram) continue;
        std::tm utc{};
        char caption[40];
        if (!gmtime_r(&image.captured_at, &utc) ||
            !std::strftime(caption, sizeof(caption), "Motion %Y-%m-%d %H:%M:%S UTC", &utc)) {
            diagnostic_event("warning", "Could not format the Telegram image timestamp");
            continue;
        }
        struct Reader { const uint8_t *data; size_t remaining; } reader{jpeg.get(), image.length};
        const common::TelegramMedia media{
            "motion.jpg", image.length,
            [](void *context, uint8_t *buffer, size_t capacity) {
                auto &source = *static_cast<Reader *>(context);
                const size_t count = std::min(capacity, source.remaining);
                std::memcpy(buffer, source.data, count);
                source.data += count;
                source.remaining -= count;
                return count;
            },
            &reader,
        };
        // Send as a file so Telegram keeps the original camera JPEG.
        const auto result = telegram.send_document(media, caption, current.thread_id);
        if (!result) {
            if (result.migrate_to_chat_id &&
                save_group(current, current_version, result.migrate_to_chat_id)) continue;
            diagnostic_eventf("warning", "Telegram motion alert failed (HTTP %d, error %s)",
                              result.http_status, esp_err_to_name(result.error));
            if (result.retry_after_seconds > 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(std::min(result.retry_after_seconds, 3600) * 1000));
            }
        }
    }
}

bool start_worker() {
    if (task) return true;
    if (!images) images = xQueueCreate(1, sizeof(Image));
    return images && xTaskCreate(worker, "telegram", 8192, nullptr, 1, &task) == pdPASS;
}

const char *change_token(std::string_view token) {
    if (!token.empty() && !valid_token(token)) return "telegram_invalid";
    Guard guard;
    if (token == settings.group.token) {
        if (!token.empty() && !start_worker()) return "telegram_error";
        if (!settings.thread_id) state = setup_state(settings);
        if (task) xTaskNotifyGive(task);
        return "telegram_saved";
    }
    Destination next{};
    if (!token.empty()) {
        if (!start_worker()) return "telegram_error";
        std::memcpy(next.group.token, token.data(), token.size());
    }
    if (store(next) != ESP_OK) return "telegram_error";

    state = State::disabled;
    ++version;
    settings = next;
    state = setup_state(next);
    Image stale;
    if (images && xQueueReceive(images, &stale, 0) == pdTRUE) heap_caps_free(stale.jpeg);
    if (task) xTaskNotifyGive(task);
    return "telegram_saved";
}

}  // namespace

void start() {
    lock = xSemaphoreCreateMutex();
    if (!lock) return;
    Guard guard;
    load();
    if (settings.group.token[0] && start_worker()) {
        state = setup_state(settings);
    }
    initialized = true;
}

bool usb_command(const char *command) {
    const std::string_view input(command);
    if (!input.starts_with("telegram ")) return false;
    const auto request = input.substr(9);
    const char *result = "telegram_error";
    if (initialized) {
        if (request == "status") result = "telegram_status";
        else if (request == "clear") result = change_token({});
        else if (request.starts_with("set ")) {
            const auto token = request.substr(4);
            result = token.empty() ? "telegram_invalid" : change_token(token);
        } else result = "telegram_invalid";
    }
    const char *status = "disabled";
    switch (state.load()) {
        case State::disabled: break;
        case State::searching: status = "searching"; break;
        case State::creating_topic: status = "creating_topic"; break;
        case State::topic_error: status = "topic_error"; break;
        case State::ready: status = "ready"; break;
    }
    std::printf("SENSORFUN_USB {\"result\":\"%s\",\"telegram\":\"%s\"}\n", result, status);
    return true;
}

bool configured() { return state != State::disabled; }

uint32_t destination() {
    const auto current = version.load();
    return state == State::ready && provisioning_is_ready() && time(nullptr) > 1700000000
        ? current : 0;
}

bool queue_jpeg(uint32_t destination_version, const uint8_t *jpeg, size_t length) {
    const uint32_t current = destination();
    if (!current || !images) {
        diagnostic_event("warning", "Telegram is not connected. Motion alert skipped.");
        return false;
    }
    if (destination_version != current || !jpeg || !length || !uxQueueSpacesAvailable(images)) return false;
    const time_t captured_at = time(nullptr);
    auto *copy = static_cast<uint8_t *>(heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!copy) return false;
    std::memcpy(copy, jpeg, length);
    const Image image{destination_version, copy, length, captured_at};
    if (xQueueSend(images, &image, 0) == pdTRUE) return true;
    heap_caps_free(copy);
    return false;
}

}  // namespace telegram_alerts
