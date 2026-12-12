#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "esp_err.h"

namespace common {

struct TelegramResult {
    esp_err_t error = ESP_OK;
    int http_status = 0;
    int retry_after_seconds = 0;

    explicit operator bool() const { return error == ESP_OK; }
};

struct TelegramMedia {
    const char *filename;
    size_t size;
    // Read up to capacity bytes from the current position. Zero signals EOF or failure.
    size_t (*read)(void *context, uint8_t *buffer, size_t capacity);
    void *context;
};

struct TelegramCommand {
    int64_t update_id;
    int64_t sender_id;
    int32_t thread_id;
    std::string name;
    std::string arguments;
};

struct TelegramCommandBatch {
    int64_t next_offset = 0;
    std::vector<TelegramCommand> commands;
};

class Telegram {
public:
    Telegram(std::string bot_token, int64_t chat_id);

    // Makes a blocking HTTPS request. Updates thread_id only on success.
    TelegramResult create_topic(const char *name, int32_t &thread_id) const;

    // Makes a blocking HTTPS request. Use zero to post to the chat's default topic.
    TelegramResult send_message(const char *text, int32_t thread_id = 0,
                                bool silent = false) const;

    TelegramResult send_photo(const TelegramMedia &photo, const char *caption = "",
                              int32_t thread_id = 0, bool silent = false) const;
    TelegramResult send_video(const TelegramMedia &video, const char *caption = "",
                              int32_t thread_id = 0, bool silent = false) const;

    TelegramResult get_bot_username(std::string &username) const;

    // One consumer per bot token. Only advance the offset after processing the batch.
    TelegramResult poll_commands(const std::string &bot_username, int64_t offset,
                                 TelegramCommandBatch &batch, int wait_seconds = 10) const;

private:
    std::string bot_token_;
    int64_t chat_id_;
};

}  // namespace common
